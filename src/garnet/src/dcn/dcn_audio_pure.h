// dcn_audio_pure.h: Pure-logic CEA-861 EDID audio parser, HDA ELD v2 builder,
// integer HDMI/DP Audio Clock Regeneration (N/CTS, M_aud/N_aud), Audio InfoFrame /
// DP SDP packet encoders, and DCN 4.01 Azalia/AFMT/DIG/DP/HDMI register programming.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "dcn41_modeset.h"
#include "dcn_hdmi_y420_pure.h"
#include "dp_edid_aux.h"
#include "edid_modes_pure.h"

namespace rdna4audio {

// ---- Boot-arg policy (default ON; `garnet-audio=0` disables) ----
inline bool boot_arg_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

// ---- DCN 4.01 audio register offsets (DMU segment 2, dcn_4_1_0_offset.h) ----
// Azalia F0 codec endpoint index/data pairs (endpoints 0..5, stride 0x0006).
// Kept strictly outside DMU segment 0 (0x12..0x5f) to avoid NBIO indirect SMN windows.
constexpr uint32_t kMaxAzaliaEndpoints      = 6u;
constexpr uint32_t kMaxDigInstances         = 4u;
constexpr uint32_t kSeg2AzEp0Index          = 0x0386u; // AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_INDEX
constexpr uint32_t kSeg2AzEp0Data           = 0x0387u; // AZF0ENDPOINT0_AZALIA_F0_CODEC_ENDPOINT_DATA
constexpr uint32_t kSeg2AzEpStride          = 0x0006u;

// Azalia indirect codec pin register indices (written to AZALIA_F0_CODEC_ENDPOINT_INDEX).
// AZF0ENDPOINT*_AZALIA_F0_CODEC_ENDPOINT_INDEX carries AZALIA_ENDPOINT_REG_INDEX in bits [13:0]
// with no separate write-enable bit.
constexpr uint32_t kAzEndpointRegIndexMask  = 0x00003fffu;
constexpr uint32_t kAzIxSpeakerAlloc        = 0x0025u; // AZALIA_F0_CODEC_PIN_CONTROL_CHANNEL_SPEAKER
constexpr uint32_t kAzIxAudioDesc0          = 0x0028u; // AZALIA_F0_CODEC_PIN_CONTROL_AUDIO_DESCRIPTOR0..13
constexpr uint32_t kAzIxSinkInfo0           = 0x003au; // AZALIA_F0_CODEC_PIN_CONTROL_SINK_INFO0..8
constexpr uint32_t kAzIxHotPlugCtrl         = 0x0054u; // AZALIA_F0_CODEC_PIN_CONTROL_HOT_PLUG_CONTROL
constexpr uint32_t kAzHotPlugClockGatingDis = (1u << 0);  // CLOCK_GATING_DISABLE
constexpr uint32_t kAzHotPlugClockOnState   = (1u << 4);  // CLOCK_ON_STATE (RO)
constexpr uint32_t kAzHotPlugAudioEnabled   = (1u << 31); // AUDIO_ENABLED
constexpr uint32_t kAzSpeakerAllocMask      = 0x0000007fu;
constexpr uint32_t kAzSpeakerHdmiConnection = (1u << 16);
constexpr uint32_t kAzSpeakerDpConnection   = (1u << 17);
constexpr uint32_t kAzDescMaxChannelsMask   = 0x00000007u;
constexpr uint32_t kAzDescSupportedFreqShift = 8u;
constexpr uint32_t kAzDescByte2Shift        = 16u;
constexpr uint32_t kAzDescSupportedFreqStereoShift = 24u;

// AFMT / DIG / HDMI / DP audio registers (DMU segment 2, DIG stride 0x124, inside dcn41_allow_ranges).
constexpr uint32_t kSeg2DigStride           = rdna4modeset::kSeg2DigStride; // 0x0124u
constexpr uint32_t kSeg2Afmt0PktCtrl2       = 0x2075u; // AFMT0_AFMT_AUDIO_PACKET_CONTROL2
constexpr uint32_t kSeg2Afmt0Iec60958_0     = 0x2078u; // AFMT0_AFMT_60958_0
constexpr uint32_t kSeg2Afmt0Iec60958_1     = 0x2079u; // AFMT0_AFMT_60958_1
constexpr uint32_t kSeg2Afmt0PktCtrl        = 0x2082u; // AFMT0_AFMT_AUDIO_PACKET_CONTROL
constexpr uint32_t kSeg2Afmt0InfoCtrl0      = 0x2083u; // AFMT0_AFMT_INFOFRAME_CONTROL0
constexpr uint32_t kSeg2Afmt0SrcCtrl        = 0x2085u; // AFMT0_AFMT_AUDIO_SRC_CONTROL
constexpr uint32_t kSeg2Afmt0MemPwr         = 0x2087u; // AFMT0_AFMT_MEM_PWR
constexpr uint32_t kSeg2Dig0HdmiAudPktCtrl  = 0x20a0u; // DIG0_HDMI_AUDIO_PACKET_CONTROL
constexpr uint32_t kSeg2Dig0HdmiAcrPktCtrl  = 0x20a1u; // DIG0_HDMI_ACR_PACKET_CONTROL
constexpr uint32_t kSeg2Dig0HdmiVbiPktCtrl  = 0x20a2u; // DIG0_HDMI_VBI_PACKET_CONTROL
constexpr uint32_t kSeg2Dig0HdmiInfoCtrl0   = 0x20a3u; // DIG0_HDMI_INFOFRAME_CONTROL0
constexpr uint32_t kSeg2Dig0HdmiInfoCtrl1   = 0x20a4u; // DIG0_HDMI_INFOFRAME_CONTROL1
constexpr uint32_t kSeg2Dig0HdmiAcr32_0     = 0x20b2u; // DIG0_HDMI_ACR_32_0
constexpr uint32_t kSeg2Dig0HdmiAcr32_1     = 0x20b3u; // DIG0_HDMI_ACR_32_1
constexpr uint32_t kSeg2Dig0HdmiAcr44_0     = 0x20b4u; // DIG0_HDMI_ACR_44_0
constexpr uint32_t kSeg2Dig0HdmiAcr44_1     = 0x20b5u; // DIG0_HDMI_ACR_44_1
constexpr uint32_t kSeg2Dig0HdmiAcr48_0     = 0x20b6u; // DIG0_HDMI_ACR_48_0
constexpr uint32_t kSeg2Dig0HdmiAcr48_1     = 0x20b7u; // DIG0_HDMI_ACR_48_1
constexpr uint32_t kSeg2Dig0AfmtCntl        = rdna4modeset::kSeg2Dig0AfmtCntl; // 0x20bau
constexpr uint32_t kSeg2Dp0SecCntl          = rdna4modeset::kSeg2Dp0SecCntl;   // 0x2141u
constexpr uint32_t kSeg2Dp0SecAudN          = 0x2147u; // DP0_DP_SEC_AUD_N
constexpr uint32_t kSeg2Dp0SecTimestamp     = 0x214bu; // DP0_DP_SEC_TIMESTAMP

// Bitfields inside AFMT / DIG / DP audio control registers (dcn_4_1_0_sh_mask.h).
constexpr uint32_t kDigAfmtAudioClockEn     = (1u << 0);
constexpr uint32_t kAfmtAudioSampleSend     = (1u << 0);
constexpr uint32_t kAfmtResetFifoWhenDis    = (1u << 11);
constexpr uint32_t kAfmt60958CsUpdate       = (1u << 26);
constexpr uint32_t kAfmtAudioInfoSource     = (1u << 6);  // AFMT_AUDIO_INFO_SOURCE
constexpr uint32_t kAfmtAudioInfoUpdate     = (1u << 7);  // AFMT_AUDIO_INFO_UPDATE
constexpr uint32_t kAfmtAudioSrcSelectMask  = 0x00000007u;
constexpr uint32_t kAfmtPktCtrl2ChannelMask = 0x0000ff00u;
constexpr uint32_t kAfmtPktCtrl2LayoutOvr   = (1u << 0);
constexpr uint32_t kAfmtPktCtrl2_60958OsfOvr = (1u << 28);
constexpr uint32_t kAfmtMemPwrDis           = (1u << 0);
constexpr uint32_t kAfmtMemPwrForceMask     = (1u << 4) | (1u << 5);
constexpr uint32_t kAfmt60958ChannelNumberMask = 0x0000000fu << 20;
constexpr uint32_t kAfmt60958ChannelL       = 1u << 20;
constexpr uint32_t kAfmt60958ChannelR       = 2u << 20;

constexpr uint32_t kSeg1AudioDtoSource      = 0x00abu; // DCCG_AUDIO_DTO_SOURCE
constexpr uint32_t kSeg1AudioDto0Phase      = 0x00acu;
constexpr uint32_t kSeg1AudioDto0Module     = 0x00adu;
constexpr uint32_t kSeg1AudioDto1Phase      = 0x00aeu;
constexpr uint32_t kSeg1AudioDto1Module     = 0x00afu;
constexpr uint32_t kAudioDto0SourceMask     = 0x00000007u;
constexpr uint32_t kAudioDtoSelMask         = 0x00000030u;
constexpr uint32_t kAudioDtoSelDp1          = 1u << 4;
constexpr uint32_t kAudioDtoPhase100Hz      = 240000u;

constexpr uint32_t kDpSecStreamEnable       = rdna4modeset::kDpSecStreamEnable; // bit 0
constexpr uint32_t kDpSecAspEnable          = (1u << 4);  // Audio Stream Packet
constexpr uint32_t kDpSecAtpEnable          = (1u << 8);  // Audio Timestamp Packet
constexpr uint32_t kDpSecAipEnable          = (1u << 12); // Audio InfoFrame Packet
constexpr uint32_t kDpSecAcmEnable          = (1u << 16); // Audio Copy Management
constexpr uint32_t kDpSecAudioBitsMask      = kDpSecAspEnable | kDpSecAtpEnable | kDpSecAipEnable | kDpSecAcmEnable;
constexpr uint32_t kDpSecTimestampModeAuto  = (1u << 0);
constexpr uint32_t kDpSecAudNDefault        = 0x00008000u; // 32768 (DP 1.4a synchronous link clock)

constexpr uint32_t kHdmiAudioDelayEnMask    = (3u << 4);  // HDMI_AUDIO_DELAY_EN [5:4]
constexpr uint32_t kHdmiAudioDelayEnVal     = (1u << 4);
constexpr uint32_t kHdmiAcrSelectMask       = (3u << 4);  // HDMI_ACR_SELECT [5:4] (0 = auto)
constexpr uint32_t kHdmiAcrSourceHw         = (0u << 8);  // HDMI_ACR_SOURCE [8]
constexpr uint32_t kHdmiAcrSourceSw         = (1u << 8);
constexpr uint32_t kHdmiAcrAutoSend         = (1u << 12); // HDMI_ACR_AUTO_SEND [12]
constexpr uint32_t kHdmiAcrAudioPriority    = (1u << 31); // HDMI_ACR_AUDIO_PRIORITY [31]
constexpr uint32_t kHdmiAcrCtsShift         = 12u;        // HDMI_ACR_CTS_{32,44,48} in bits [31:12]
constexpr uint32_t kHdmiAcrCtsMask          = 0x000fffffu;
constexpr uint32_t kHdmiAcrNMask            = 0x000fffffu;
constexpr uint32_t kHdmiAudioInfoSend       = (1u << 4);
constexpr uint32_t kHdmiAudioInfoCont       = (1u << 5);
constexpr uint32_t kHdmiAudioInfoLineMask   = 0x00003f00u;

// Strict allowlist predicate for the 12 DMU seg2 Azalia codec endpoint INDEX/DATA registers only.
inline bool isAzaliaEndpointSeg2(uint32_t seg2Off) {
	if (seg2Off < kSeg2AzEp0Index) return false;
	const uint32_t rel = seg2Off - kSeg2AzEp0Index;
	const uint32_t ep = rel / kSeg2AzEpStride;
	const uint32_t reg = rel % kSeg2AzEpStride;
	return ep < kMaxAzaliaEndpoints && (reg == 0u || reg == 1u);
}

inline uint32_t azaliaEpIndexReg(uint32_t endpoint) {
	return kSeg2AzEp0Index + endpoint * kSeg2AzEpStride;
}

inline uint32_t azaliaEpDataReg(uint32_t endpoint) {
	return kSeg2AzEp0Data + endpoint * kSeg2AzEpStride;
}

// ---- CEA-861 EDID Audio Capabilities & ELD structures ----
constexpr size_t kMaxSads          = 15u;
constexpr size_t kMaxEldBytes      = 128u;
constexpr size_t kMaxMonitorName   = 16u;

// CEA-861 Short Audio Descriptor sample rate bitmask (byte 1 bits [6:0]).
constexpr uint8_t kRateBit32k      = (1u << 0);
constexpr uint8_t kRateBit44k1     = (1u << 1);
constexpr uint8_t kRateBit48k      = (1u << 2);
constexpr uint8_t kRateBit88k2     = (1u << 3);
constexpr uint8_t kRateBit96k      = (1u << 4);
constexpr uint8_t kRateBit176k4    = (1u << 5);
constexpr uint8_t kRateBit192k     = (1u << 6);

// CEA-861 Audio Coding Type (byte 0 bits [6:3]).
constexpr uint8_t kFormatLpcm      = 1u;

struct ShortAudioDesc {
	uint8_t raw[3];
	uint8_t format;      // bits [6:3] of raw[0] (1 = LPCM)
	uint8_t maxChannels; // (raw[0] & 7) + 1
	uint8_t rateMask;    // raw[1] & 0x7F
	uint8_t byte2;       // LPCM bit depth mask [2:0] or compressed max bitrate / codec flags
};

struct EdidAudioCaps {
	bool valid;
	bool audioSupported;
	bool basicAudio;
	uint8_t ceaVersion;
	uint8_t speakerAlloc;
	uint8_t mfgId[2];
	uint8_t productCode[2];
	char monitorName[kMaxMonitorName + 1u];
	uint8_t monitorNameLen;
	uint8_t sadCount;
	ShortAudioDesc sads[kMaxSads];
	uint8_t lpcmRateMask;   // Union of supported LPCM sample rate bits
	uint8_t lpcmBitMask;    // Union of LPCM bit depth bits (bit0=16, bit1=20, bit2=24)
	uint8_t maxChannels;    // Maximum LPCM (or overall) channel count
};

struct EldPacket {
	uint8_t bytes[kMaxEldBytes];
	size_t length;
	bool valid;
};

struct AcrParams {
	uint32_t sampleRateHz;
	uint32_t n;
	uint32_t cts;
	bool valid;
};

struct DpAudioMN {
	uint32_t sampleRateHz;
	uint32_t nAud;
	uint32_t mAud;
	bool valid;
};

struct AudioInfoFrame {
	uint8_t bytes[14]; // 3-byte HDMI header + 1-byte checksum + 10-byte payload
};

struct AudioConfig {
	uint32_t sampleRateHz;  // 32000, 44100, 48000, 88200, 96000, 176400, 192000
	uint8_t channels;       // 2..8
	uint8_t bitsPerSample;  // 16, 20, 24
	uint8_t speakerAlloc;   // CTA-861 speaker allocation byte
	uint32_t endpoint;      // Azalia endpoint index (0..5), dynamically bound to active stream
};

// Parse CTA-861 Audio Data Blocks, Speaker Allocation Data Block, Basic Audio flag,
// and EDID base block identity/monitor name. Fails closed on null/corrupt EDID.
inline bool parseEdidAudioCaps(const uint8_t *edid, size_t len, EdidAudioCaps *out) {
	if (!out) return false;
	*out = EdidAudioCaps {};
	if (!edid || len < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(edid)) {
		return false;
	}
	out->valid = true;
	out->mfgId[0] = edid[8];
	out->mfgId[1] = edid[9];
	out->productCode[0] = edid[10];
	out->productCode[1] = edid[11];

	// Monitor name from base block descriptor tag 0xFC.
	for (size_t i = 0u; i < 4u; ++i) {
		const uint8_t *d = edid + 54u + i * 18u;
		if (d[0] == 0u && d[1] == 0u && d[2] == 0u && d[3] == 0xfcu && d[4] == 0u) {
			size_t n = 0u;
			for (size_t j = 0u; j < 13u && n < kMaxMonitorName; ++j) {
				const uint8_t c = d[5u + j];
				if (c == 0x0au || c == 0x00u) break;
				out->monitorName[n++] = (c >= 0x20u && c <= 0x7eu) ? static_cast<char>(c) : '?';
			}
			while (n > 0u && out->monitorName[n - 1u] == ' ') --n;
			out->monitorName[n] = '\0';
			out->monitorNameLen = static_cast<uint8_t>(n);
			break;
		}
	}

	size_t blockIndices[rdna4edidmodes::MaxBlocks] {};
	const size_t validBlocks = rdna4edidmodes::readExtensions(edid, len, blockIndices);
	bool sawSpeakerAlloc = false;

	for (size_t b = 1u; b < validBlocks; ++b) {
		const uint8_t *ext = edid + blockIndices[b] * rdna4edidmodes::BlockSize;
		if (ext[0] != 0x02u) continue; // CTA-861 extension only
		if (ext[1] > out->ceaVersion) out->ceaVersion = ext[1];
		if ((ext[3] & 0x40u) != 0u) out->basicAudio = true;

		const size_t dtdStart = ext[2];
		if (dtdStart <= 4u || dtdStart > rdna4edidmodes::BlockSize - 1u) continue;
		size_t pos = 4u;
		while (pos < dtdStart) {
			const uint8_t hdr = ext[pos];
			const uint8_t tag = (hdr >> 5) & 0x07u;
			const size_t dbLen = hdr & 0x1fu;
			if (pos + 1u + dbLen > dtdStart) break;
			if (tag == 1u) { // Audio Data Block (3 bytes per SAD)
				for (size_t off = 0u; off + 3u <= dbLen && out->sadCount < kMaxSads; off += 3u) {
					const uint8_t *s = ext + pos + 1u + off;
					const uint8_t fmt = (s[0] >> 3) & 0x0fu;
					if (fmt == 0u) continue; // Reserved format 0 ignored
					ShortAudioDesc &dst = out->sads[out->sadCount++];
					dst.raw[0] = s[0];
					dst.raw[1] = s[1];
					dst.raw[2] = s[2];
					dst.format = fmt;
					dst.maxChannels = static_cast<uint8_t>((s[0] & 0x07u) + 1u);
					dst.rateMask = static_cast<uint8_t>(s[1] & 0x7fu);
					dst.byte2 = s[2];
					if (fmt == kFormatLpcm) {
						out->lpcmRateMask |= dst.rateMask;
						out->lpcmBitMask |= static_cast<uint8_t>(dst.byte2 & 0x07u);
						if (dst.maxChannels > out->maxChannels) out->maxChannels = dst.maxChannels;
					} else if (out->maxChannels == 0u && dst.maxChannels > out->maxChannels) {
						out->maxChannels = dst.maxChannels;
					}
				}
			} else if (tag == 4u && dbLen >= 1u) { // Speaker Allocation Data Block
				out->speakerAlloc |= ext[pos + 1u];
				sawSpeakerAlloc = true;
			}
			pos += 1u + dbLen;
		}
	}

	if (out->basicAudio && out->sadCount == 0u) {
		// CTA-861 Basic Audio implies 2-channel 16-bit LPCM at 32/44.1/48 kHz.
		out->lpcmRateMask |= (kRateBit32k | kRateBit44k1 | kRateBit48k);
		out->lpcmBitMask |= 0x01u;
		out->maxChannels = 2u;
	}
	if ((out->basicAudio || out->sadCount > 0u) && !sawSpeakerAlloc) {
		out->speakerAlloc = 0x01u; // FL/FR default
	}
	out->audioSupported = out->basicAudio || (out->sadCount > 0u);
	return true;
}

// Build an HDA 1.0a ELD v2 binary packet from parsed EDID audio capabilities.
// connType: 0 = HDMI, 1 = DisplayPort.
inline bool buildEld(const EdidAudioCaps &caps, uint8_t connType, uint64_t portId, EldPacket *out) {
	if (!out) return false;
	*out = EldPacket {};
	if (!caps.valid || !caps.audioSupported) return false;

	const uint8_t mnl = (caps.monitorNameLen <= kMaxMonitorName)
	                        ? caps.monitorNameLen : static_cast<uint8_t>(kMaxMonitorName);
	uint8_t sadCount = caps.sadCount;
	if (sadCount > kMaxSads) sadCount = static_cast<uint8_t>(kMaxSads);
	// Bound total baseline payload to kMaxEldBytes.
	while (sadCount > 0u && (20u + static_cast<size_t>(mnl) + static_cast<size_t>(sadCount) * 3u) > kMaxEldBytes) {
		--sadCount;
	}

	const size_t rawLen = 20u + static_cast<size_t>(mnl) + static_cast<size_t>(sadCount) * 3u;
	const size_t alignedLen = (rawLen + 3u) & ~static_cast<size_t>(3u);
	if (alignedLen > kMaxEldBytes || alignedLen < 20u) return false;

	memset(out->bytes, 0, sizeof(out->bytes));
	// HDA Spec 1.0a Table 90:
	// Byte 0: ELD_Ver[7:3] = 2 (0x10), reserved[2:0] = 0
	out->bytes[0] = (2u << 3);
	// Byte 2: Baseline_ELD_Len in dwords (excluding 4-byte header)
	out->bytes[2] = static_cast<uint8_t>((alignedLen - 4u) / 4u);
	// Byte 4: CEA_EDID_Ver[7:5] | MNL[4:0]
	const uint8_t ceaVerField = (caps.ceaVersion >= 3u) ? 3u : (caps.ceaVersion & 0x07u);
	out->bytes[4] = static_cast<uint8_t>((ceaVerField << 5) | (mnl & 0x1fu));
	// Byte 5: SAD_Count[7:4] | Conn_Type[3:2] | S_AI[1] | HDCP[0]
	out->bytes[5] = static_cast<uint8_t>(((sadCount & 0x0fu) << 4) | ((connType & 0x03u) << 2));
	// Byte 6: Aud_Synch_Delay (0 = unknown/0 ms)
	out->bytes[6] = 0u;
	// Byte 7: Speaker_Allocation
	out->bytes[7] = caps.speakerAlloc ? caps.speakerAlloc : 0x01u;
	// Bytes 8..15: Port_ID (little-endian)
	for (size_t i = 0u; i < 8u; ++i) {
		out->bytes[8u + i] = static_cast<uint8_t>((portId >> (i * 8u)) & 0xffu);
	}
	// Bytes 16..17: Manufacturer_Name, Bytes 18..19: Product_Code
	out->bytes[16] = caps.mfgId[0];
	out->bytes[17] = caps.mfgId[1];
	out->bytes[18] = caps.productCode[0];
	out->bytes[19] = caps.productCode[1];
	// Bytes 20..: Monitor_Name_String followed by 3-byte SADs
	for (size_t i = 0u; i < mnl; ++i) {
		out->bytes[20u + i] = static_cast<uint8_t>(caps.monitorName[i]);
	}
	for (size_t i = 0u; i < sadCount; ++i) {
		const size_t base = 20u + mnl + i * 3u;
		out->bytes[base + 0u] = caps.sads[i].raw[0];
		out->bytes[base + 1u] = caps.sads[i].raw[1];
		out->bytes[base + 2u] = caps.sads[i].raw[2];
	}

	out->length = alignedLen;
	out->valid = true;
	return true;
}

// Compute overflow-safe rounded integer (a * b) / d without __uint128 division (safe under -mkernel).
inline uint64_t mulDivRoundU64(uint64_t a, uint64_t b, uint64_t d) {
	if (d == 0ULL) return 0ULL;
	// Split a = q*d + r so (a*b)/d = q*b + (r*b)/d; both terms stay well below 2^64 for all
	// display clocks (<= 3e9 Hz) and audio N values (<= 2^20).
	const uint64_t q = a / d;
	const uint64_t r = a % d;
	return q * b + ((r * b + d / 2ULL) / d);
}

inline bool isSupportedSampleRate(uint32_t sampleRateHz) {
	switch (sampleRateHz) {
		case 32000u:
		case 44100u:
		case 48000u:
		case 88200u:
		case 96000u:
		case 176400u:
		case 192000u:
			return true;
		default:
			return false;
	}
}

// HDMI 1.4b/2.0 Audio Clock Regeneration (N, CTS) calculator.
// Uses CEA-861 / HDMI Table 7-1..7-3 exact N values for standard 1000/1001 and integer clocks,
// and exact integer N/CTS derivation for arbitrary pixel clocks (1080p, 1440p, 4K120, 4K160, etc.).
inline AcrParams computeHdmiAcr(uint64_t pixelClockHz, uint32_t sampleRateHz) {
	AcrParams out {};
	if (pixelClockHz < 25000000ULL || pixelClockHz > rdna4edidmodes::MaxPixelClockHz ||
	    !isSupportedSampleRate(sampleRateHz)) {
		return out;
	}

	// Standard recommended base N = 128 * fs / 1000 (exact for 32/48/96/192 kHz, standard HDMI value for 44.1/88.2/176.4).
	uint32_t n = 0u;
	switch (sampleRateHz) {
		case 32000u:  n = 4096u;  break;
		case 44100u:  n = 6272u;  break;
		case 48000u:  n = 6144u;  break;
		case 88200u:  n = 12544u; break;
		case 96000u:  n = 12288u; break;
		case 176400u: n = 25088u; break;
		case 192000u: n = 24576u; break;
		default: return out;
	}

	// HDMI Table 7-1..7-3 exact N overrides for NTSC 1000/1001 fractional clocks and 25.175 MHz.
	struct ExactNRow {
		uint64_t pclkHz;
		uint32_t tolHz;
		uint32_t n32;
		uint32_t n44;
		uint32_t n48;
	};
	static constexpr ExactNRow kExactTable[] = {
		{  25174825ULL, 1000u,  4576u,  7007u,  6864u }, // 25.2 / 1.001 MHz
		{  74175824ULL, 1000u, 11648u, 17836u, 11648u }, // 74.25 / 1.001 MHz
		{ 148351648ULL, 1000u, 11648u,  8918u,  5824u }, // 148.5 / 1.001 MHz
		{ 296703297ULL, 1000u,  5824u,  4459u,  5824u }, // 297.0 / 1.001 MHz
		{ 593406593ULL, 1000u,  5824u,  8918u,  5824u }, // 594.0 / 1.001 MHz
	};
	for (size_t i = 0u; i < sizeof(kExactTable) / sizeof(kExactTable[0]); ++i) {
		const uint64_t diff = (pixelClockHz >= kExactTable[i].pclkHz)
		                          ? (pixelClockHz - kExactTable[i].pclkHz)
		                          : (kExactTable[i].pclkHz - pixelClockHz);
		if (diff <= kExactTable[i].tolHz) {
			if (sampleRateHz == 32000u)       n = kExactTable[i].n32;
			else if (sampleRateHz == 44100u)  n = kExactTable[i].n44;
			else if (sampleRateHz == 88200u)  n = kExactTable[i].n44 * 2u;
			else if (sampleRateHz == 176400u) n = kExactTable[i].n44 * 4u;
			else if (sampleRateHz == 48000u)  n = kExactTable[i].n48;
			else if (sampleRateHz == 96000u)  n = kExactTable[i].n48 * 2u;
			else if (sampleRateHz == 192000u) n = kExactTable[i].n48 * 4u;
			break;
		}
	}

	// Exact HDMI 1.4b Section 7.2 formula: 128 * fs = pixelClockHz * N / CTS  =>  CTS = (pixelClockHz * N) / (128 * fs).
	// If CTS exceeds the 20-bit hardware ceiling at ultra-high pixel clocks, scale N down within
	// the legal HDMI range [128*fs/1500, 128*fs/300] so CTS stays representable in 20 bits.
	const uint64_t denom = 128ULL * static_cast<uint64_t>(sampleRateHz);
	uint64_t cts64 = mulDivRoundU64(pixelClockHz, static_cast<uint64_t>(n), denom);
	if (cts64 > kHdmiAcrCtsMask) {
		const uint32_t minLegalN = static_cast<uint32_t>((denom + 1499ULL) / 1500ULL);
		const uint64_t maxFittingN = (static_cast<uint64_t>(kHdmiAcrCtsMask) * denom) / pixelClockHz;
		if (maxFittingN >= minLegalN) {
			uint32_t scaledN = static_cast<uint32_t>(maxFittingN);
			// Round down to multiple of 128 when possible for clean integer ratios.
			if ((scaledN & ~127u) >= minLegalN) scaledN &= ~127u;
			n = scaledN;
			cts64 = mulDivRoundU64(pixelClockHz, static_cast<uint64_t>(n), denom);
		}
	}
	if (cts64 == 0ULL || cts64 > kHdmiAcrCtsMask || n == 0u || n > kHdmiAcrNMask) return out;

	out.sampleRateHz = sampleRateHz;
	out.n = n;
	out.cts = static_cast<uint32_t>(cts64);
	out.valid = true;
	return out;
}

// DisplayPort Audio M_aud / N_aud integer calculator (DP 1.4a Section 2.2.5.2).
// linkSymClkHz is the per-lane LS_Clk (e.g. 162/270/540/810 MHz for RBR/HBR/HBR2/HBR3).
inline DpAudioMN computeDpAudioMN(uint64_t linkSymClkHz, uint32_t sampleRateHz,
                                  uint32_t nAud = kDpSecAudNDefault) {
	DpAudioMN out {};
	if (linkSymClkHz < 100000000ULL || !isSupportedSampleRate(sampleRateHz) ||
	    nAud == 0u || nAud > 0x00ffffffu) {
		return out;
	}
	// DP 1.4a: M_aud / N_aud = (512 * fs) / f_LS_Clk  =>  M_aud = (512 * fs * N_aud) / linkSymClkHz.
	const uint64_t num = 512ULL * static_cast<uint64_t>(sampleRateHz);
	const uint64_t mAud64 = mulDivRoundU64(num, static_cast<uint64_t>(nAud), linkSymClkHz);
	if (mAud64 == 0ULL || mAud64 > 0x00ffffffu) return out;

	out.sampleRateHz = sampleRateHz;
	out.nAud = nAud;
	out.mAud = static_cast<uint32_t>(mAud64);
	out.valid = true;
	return out;
}

// Map CTA-861 Speaker Allocation byte to CEA-861-G Audio InfoFrame CA (Channel Allocation) byte.
inline uint8_t speakerAllocToCa(uint8_t speakerAlloc, uint8_t channels) {
	if (channels <= 2u) return 0x00u; // FL/FR
	if ((speakerAlloc & 0x4fu) == 0x4fu && channels >= 8u) return 0x13u; // 7.1
	if ((speakerAlloc & 0x0fu) == 0x0fu && channels >= 6u) return 0x0bu; // 5.1
	if ((speakerAlloc & 0x07u) == 0x07u && channels >= 4u) return 0x03u; // 3.1
	return 0x00u;
}

// Encode CEA-861-G 14-byte HDMI Audio InfoFrame (HB0..HB2 + checksum + PB1..PB10).
// Per CEA-861-G Table 28, coding type / sample frequency / sample size are 0 ("refer to stream header")
// while channel count (CC = channels - 1) and channel allocation (CA) are explicitly set.
inline void packHdmiAudioInfoFrame(uint8_t channels, uint8_t speakerAlloc, AudioInfoFrame *out) {
	if (!out) return;
	memset(out->bytes, 0, sizeof(out->bytes));
	const uint8_t ch = (channels >= 2u && channels <= 8u) ? channels : 2u;
	out->bytes[0] = 0x84u; // Audio InfoFrame type
	out->bytes[1] = 0x01u; // Version 1
	out->bytes[2] = 0x0au; // Payload length = 10 bytes
	// bytes[3] = checksum computed below
	out->bytes[4] = static_cast<uint8_t>((ch - 1u) & 0x07u); // PB1: CT=0 (refer to stream), CC=ch-1
	out->bytes[5] = 0x00u;                                    // PB2: SF=0, SS=0 (refer to stream)
	out->bytes[6] = 0x00u;                                    // PB3: reserved
	out->bytes[7] = speakerAllocToCa(speakerAlloc, ch);       // PB4: CA
	out->bytes[8] = 0x00u;                                    // PB5: DM_INH=0, LSV=0, LFEPBL=0

	uint32_t sum = 0u;
	for (size_t i = 0u; i < 14u; ++i) {
		if (i != 3u) sum += out->bytes[i];
	}
	out->bytes[3] = static_cast<uint8_t>((256u - (sum & 0xffu)) & 0xffu);
}

// Encode 36-byte DP 1.4 Audio InfoFrame Secondary Data Packet (4-byte header + 32-byte DB).
inline void packDpAudioInfoFrameSdp(uint8_t channels, uint8_t speakerAlloc, uint8_t out[36]) {
	if (!out) return;
	memset(out, 0, 36u);
	AudioInfoFrame hdmi {};
	packHdmiAudioInfoFrame(channels, speakerAlloc, &hdmi);
	out[0] = 0x00u; // HB0: SDP ID
	out[1] = 0x84u; // HB1: DP Audio InfoFrame SDP (0x80 | 0x04)
	out[2] = 0x1bu; // HB2: DP 1.4 Audio InfoFrame length code
	out[3] = 0x44u; // HB3: DP 1.4 version (0x11 << 2)
	// DB0..DB9 carry CEA-861 PB1..PB10 (without HDMI checksum byte).
	memcpy(out + 4u, hdmi.bytes + 4u, 10u);
}

// Build IEC 60958-3 consumer channel status dwords (AFMT_60958_0, AFMT_60958_1) for LPCM.
inline void buildIec60958Status(uint32_t sampleRateHz, uint8_t bitsPerSample,
                                uint32_t *outCs0, uint32_t *outCs1) {
	// Sampling frequency code in IEC 60958-3 byte 3 bits [3:0] -> AFMT_60958_0 bits [27:24].
	uint32_t sfCode = 0x02u; // 48 kHz default
	switch (sampleRateHz) {
		case 44100u:  sfCode = 0x00u; break;
		case 48000u:  sfCode = 0x02u; break;
		case 32000u:  sfCode = 0x03u; break;
		case 88200u:  sfCode = 0x08u; break;
		case 96000u:  sfCode = 0x0au; break;
		case 176400u: sfCode = 0x0cu; break;
		case 192000u: sfCode = 0x0eu; break;
		default:      sfCode = 0x02u; break;
	}
	// Word length in byte 4 bits [3:0] -> AFMT_60958_1 bits [3:0]: 0x2=16-bit, 0xa=20-bit, 0xb=24-bit.
	uint32_t wlCode = 0x02u;
	if (bitsPerSample >= 24u)      wlCode = 0x0bu;
	else if (bitsPerSample >= 20u) wlCode = 0x0au;

	// Consumer LPCM, copyright asserted (bit 2), category code = general (0x00).
	if (outCs0) *outCs0 = (1u << 2) | kAfmt60958ChannelL | (sfCode << 24);
	if (outCs1) *outCs1 = wlCode | kAfmt60958ChannelR;
}

inline uint8_t rateBitForHz(uint32_t sampleRateHz) {
	switch (sampleRateHz) {
		case 32000u:  return kRateBit32k;
		case 44100u:  return kRateBit44k1;
		case 48000u:  return kRateBit48k;
		case 88200u:  return kRateBit88k2;
		case 96000u:  return kRateBit96k;
		case 176400u: return kRateBit176k4;
		case 192000u: return kRateBit192k;
		default:      return 0u;
	}
}

// Select a preferred LPCM sample rate supported by the sink (prefers 48 kHz -> 44.1 kHz -> 32 kHz -> 96 kHz).
inline uint32_t choosePreferredSampleRate(const EdidAudioCaps &caps) {
	if (!caps.audioSupported) return 0u;
	if (caps.lpcmRateMask & kRateBit48k)   return 48000u;
	if (caps.lpcmRateMask & kRateBit44k1)  return 44100u;
	if (caps.lpcmRateMask & kRateBit32k)   return 32000u;
	if (caps.lpcmRateMask & kRateBit96k)   return 96000u;
	if (caps.lpcmRateMask & kRateBit192k)  return 192000u;
	if (caps.lpcmRateMask & kRateBit88k2)  return 88200u;
	if (caps.lpcmRateMask & kRateBit176k4) return 176400u;
	return 48000u;
}

// Select an Azalia endpoint dynamically from the active output (prefers DIG index when < kMaxAzaliaEndpoints).
inline uint32_t selectEndpointForOutput(const rdna4aux::ActiveOutput &out) {
	if (!out.found) return 0u;
	if (out.dig < kMaxAzaliaEndpoints) return out.dig;
	if (out.otg < kMaxAzaliaEndpoints) return out.otg;
	return 0u;
}

// Hardware I/O abstraction for display audio programming.
struct AudioHw {
	void *cookie;
	uint32_t (*rdSeg1)(void *cookie, uint32_t seg1Off);
	bool (*wrSeg1)(void *cookie, uint32_t seg1Off, uint32_t val);          // dcn41_allow_ranges guarded
	uint32_t (*rdSeg2)(void *cookie, uint32_t seg2Off);
	bool (*wrSeg2)(void *cookie, uint32_t seg2Off, uint32_t val);          // dcn41_allow_ranges guarded
	bool (*wrAzaliaSeg2)(void *cookie, uint32_t seg2Off, uint32_t val);    // isAzaliaEndpointSeg2 guarded
	uint32_t dpDtoSourceClockKhz;
};

struct ProgramResult {
	bool ok;
	bool azaliaProgrammed;
	bool afmtProgrammed;
	bool transportProgrammed;
	uint32_t endpoint;
	uint32_t dig;
	uint32_t sampleRateHz;
	uint32_t acrN;
	uint32_t acrCts;
	uint32_t dpAudN;
};

// Indirect Azalia codec pin register write helper (strictly guarded by isAzaliaEndpointSeg2).
inline bool writeAzaliaIndirect(const AudioHw &hw, uint32_t endpoint, uint32_t index, uint32_t data) {
	if (!hw.wrAzaliaSeg2 || endpoint >= kMaxAzaliaEndpoints) return false;
	const uint32_t idxReg = azaliaEpIndexReg(endpoint);
	const uint32_t datReg = azaliaEpDataReg(endpoint);
	if (!isAzaliaEndpointSeg2(idxReg) || !isAzaliaEndpointSeg2(datReg)) return false;
	if (!hw.wrAzaliaSeg2(hw.cookie, idxReg, index & kAzEndpointRegIndexMask)) return false;
	return hw.wrAzaliaSeg2(hw.cookie, datReg, data);
}

inline bool readAzaliaIndirect(const AudioHw &hw, uint32_t endpoint, uint32_t index,
                              uint32_t *data) {
	if (!hw.rdSeg2 || !hw.wrAzaliaSeg2 || !data || endpoint >= kMaxAzaliaEndpoints) return false;
	const uint32_t idxReg = azaliaEpIndexReg(endpoint);
	const uint32_t datReg = azaliaEpDataReg(endpoint);
	if (!isAzaliaEndpointSeg2(idxReg) || !isAzaliaEndpointSeg2(datReg)) return false;
	if (!hw.wrAzaliaSeg2(hw.cookie, idxReg, index & kAzEndpointRegIndexMask)) return false;
	const uint32_t value = hw.rdSeg2(hw.cookie, datReg);
	if (value == 0xffffffffu) return false;
	*data = value;
	return true;
}

inline bool programWallDto(const AudioHw &hw, const rdna4aux::ActiveOutput &out,
                           uint64_t pixelClockHz) {
	if (!hw.rdSeg1 || !hw.wrSeg1) return false;
	const uint32_t sourcePrev = hw.rdSeg1(hw.cookie, kSeg1AudioDtoSource);
	if (sourcePrev == 0xffffffffu) return false;

	if (out.isDp) {
		if (hw.dpDtoSourceClockKhz == 0u) return false;
		if (!hw.wrSeg1(hw.cookie, kSeg1AudioDtoSource,
		               (sourcePrev & ~kAudioDtoSelMask) | kAudioDtoSelDp1)) {
			return false;
		}
		if (!hw.wrSeg1(hw.cookie, kSeg1AudioDto1Module, hw.dpDtoSourceClockKhz * 10u)) {
			return false;
		}
		return hw.wrSeg1(hw.cookie, kSeg1AudioDto1Phase, kAudioDtoPhase100Hz);
	}

	const uint64_t module = pixelClockHz / 100u;
	if (module == 0u || module > 0xffffffffull) return false;
	if (!hw.wrSeg1(hw.cookie, kSeg1AudioDtoSource,
	               (sourcePrev & ~(kAudioDto0SourceMask | kAudioDtoSelMask)) |
	                   (out.otg & kAudioDto0SourceMask))) {
		return false;
	}
	if (!hw.wrSeg1(hw.cookie, kSeg1AudioDto0Module, static_cast<uint32_t>(module))) {
		return false;
	}
	return hw.wrSeg1(hw.cookie, kSeg1AudioDto0Phase, kAudioDtoPhase100Hz);
}

// Check whether the shared DCCG audio wall-clock DTO still targets `out`
// (another active display head may have re-aimed DCCG_AUDIO_DTO_SOURCE).
inline bool wallDtoMatches(const AudioHw &hw, const rdna4aux::ActiveOutput &out,
                           uint64_t pixelClockHz) {
	if (!hw.rdSeg1 || !out.found) return false;
	const uint32_t src = hw.rdSeg1(hw.cookie, kSeg1AudioDtoSource);
	if (src == 0xffffffffu) return false;
	if (out.isDp) {
		if (hw.dpDtoSourceClockKhz == 0u) return false;
		if ((src & kAudioDtoSelMask) != kAudioDtoSelDp1) return false;
		const uint32_t mod = hw.rdSeg1(hw.cookie, kSeg1AudioDto1Module);
		const uint32_t phase = hw.rdSeg1(hw.cookie, kSeg1AudioDto1Phase);
		return mod == hw.dpDtoSourceClockKhz * 10u && phase == kAudioDtoPhase100Hz;
	}
	const uint64_t module = pixelClockHz / 100u;
	if (module == 0u || module > 0xffffffffull) return false;
	if ((src & kAudioDtoSelMask) != 0u) return false;
	if ((src & kAudioDto0SourceMask) != (out.otg & kAudioDto0SourceMask)) return false;
	const uint32_t mod = hw.rdSeg1(hw.cookie, kSeg1AudioDto0Module);
	const uint32_t phase = hw.rdSeg1(hw.cookie, kSeg1AudioDto0Phase);
	return mod == static_cast<uint32_t>(module) && phase == kAudioDtoPhase100Hz;
}

// Clock the HDMI TMDS audio registers count against. TMDS sends YCbCr 4:2:0 at half the timing's
// pixel clock, so the wall DTO and N/CTS need the halved value. The live OPTC format is read
// because a mode set can fall back to 4:2:0 or RGB after the caller picked its timing.
inline uint64_t liveAudioPixelClockHz(const AudioHw &hw, const rdna4aux::ActiveOutput &out,
                                      uint64_t pixelClockHz) {
	if (!out.found || out.isDp || out.isHpo || out.otg >= 4u || !hw.rdSeg2) return pixelClockHz;
	const uint32_t fmt = hw.rdSeg2(hw.cookie, rdna4hdmi420::kSeg2Optc0DataFmt +
	                                              out.otg * rdna4hdmi420::kSeg2OdmStride);
	const bool y420 = fmt != 0xffffffffu &&
	                  (fmt & rdna4hdmi420::kOptcDataFmtMask) == 2u;
	return y420 ? pixelClockHz / 2u : pixelClockHz;
}

// Displays with running audio. They share one DCCG wall-clock DTO, so when the display it follows
// stops, the DTO has to move to one that still plays.
struct WallDtoClients {
	struct Entry {
		const void *owner { nullptr };
		rdna4aux::ActiveOutput out {};
		uint64_t pixelClockHz { 0u };
	};
	static constexpr uint32_t kMax = 4u;
	Entry entries[kMax] {};
};

inline void wallDtoRemove(WallDtoClients &c, const void *owner) {
	for (auto &e : c.entries) {
		if (e.owner == owner) e = {};
	}
}

inline void wallDtoAdd(WallDtoClients &c, const void *owner, const rdna4aux::ActiveOutput &out,
                       uint64_t pixelClockHz) {
	wallDtoRemove(c, owner);
	for (auto &e : c.entries) {
		if (e.owner == nullptr) {
			e.owner = owner;
			e.out = out;
			e.pixelClockHz = pixelClockHz;
			return;
		}
	}
}

// Point the DTO at a display that still plays, unless it already follows one. HDMI goes first, as
// in dce110_setup_audio_dto.
inline bool wallDtoRetarget(const AudioHw &hw, const WallDtoClients &c) {
	for (const auto &e : c.entries) {
		if (e.owner != nullptr && wallDtoMatches(hw, e.out, e.pixelClockHz)) return true;
	}
	for (uint32_t pass = 0u; pass < 2u; ++pass) {
		const bool wantDp = pass != 0u;
		for (const auto &e : c.entries) {
			if (e.owner != nullptr && e.out.isDp == wantDp) return programWallDto(hw, e.out, e.pixelClockHz);
		}
	}
	return true;
}

struct LiveAudioKey {
	bool active { false };
	bool azaliaProgrammed { false };
	bool isDp { false };
	bool isHpo { false };
	uint32_t dig { 0u };
	uint32_t hpoStreamEnc { 0u };
	uint32_t endpoint { 0u };
	uint32_t sampleRateHz { 0u };
	uint8_t channels { 0u };
	uint8_t bitsPerSample { 0u };
	uint8_t speakerAlloc { 0u };
	uint8_t dpLinkRateCode { 0u };
	uint64_t pixelClockHz { 0u };
};

inline AudioConfig resolveEffectiveAudioConfig(const rdna4aux::ActiveOutput &out,
                                               const EdidAudioCaps &caps,
                                               const AudioConfig *overrideCfg) {
	if (overrideCfg) return *overrideCfg;
	AudioConfig cfg {};
	cfg.sampleRateHz = choosePreferredSampleRate(caps);
	cfg.channels = (caps.maxChannels >= 2u && caps.maxChannels <= 8u) ? caps.maxChannels : 2u;
	// The HDA shared-memory HAL path supplies S16 frames, so keep the
	// IEC 60958 word length in lockstep even if the sink accepts more.
	cfg.bitsPerSample = 16u;
	cfg.speakerAlloc = caps.speakerAlloc ? caps.speakerAlloc : 0x01u;
	cfg.endpoint = selectEndpointForOutput(out);
	return cfg;
}

inline bool liveAudioMatches(const LiveAudioKey &live, const rdna4aux::ActiveOutput &out,
                             const AudioConfig &cfg, uint64_t pixelClockHz,
                             uint8_t dpLinkRateCode, bool needAzalia) {
	if (!live.active || !out.found) return false;
	if (needAzalia && !live.azaliaProgrammed) return false;
	if (live.isDp != out.isDp || live.isHpo != out.isHpo || live.dig != out.dig) return false;
	if (out.isHpo && live.hpoStreamEnc != out.hpoStreamEnc) return false;
	if (live.endpoint != cfg.endpoint || live.sampleRateHz != cfg.sampleRateHz ||
	    live.channels != cfg.channels || live.bitsPerSample != cfg.bitsPerSample ||
	    live.speakerAlloc != cfg.speakerAlloc) {
		return false;
	}
	if (live.pixelClockHz != pixelClockHz) return false;
	if (out.isDp && live.dpLinkRateCode != dpLinkRateCode) return false;
	return true;
}

// Program DCN 4.01 Azalia endpoint + AFMT + DP/HDMI audio transport for the active output.
// Preserves all non-audio bits in DP_SEC_CNTL (DSC PPS, HDR10 GSP0/GSP3, VRR GSP4/GSP5).
inline ProgramResult configureDisplayAudio(const AudioHw &hw, const rdna4aux::ActiveOutput &out,
                                           const EdidAudioCaps &caps, uint64_t pixelClockHz,
                                           uint8_t dpLinkRateCode = 0x1eu,
                                           const AudioConfig *overrideCfg = nullptr) {
	ProgramResult res {};
	if (!hw.rdSeg1 || !hw.wrSeg1 || !hw.rdSeg2 || !hw.wrSeg2 ||
	    !out.found || out.dig >= kMaxDigInstances || !caps.audioSupported) {
		return res;
	}

	const AudioConfig cfg = resolveEffectiveAudioConfig(out, caps, overrideCfg);
	if (!isSupportedSampleRate(cfg.sampleRateHz) || cfg.endpoint >= kMaxAzaliaEndpoints) {
		return res;
	}

	const uint32_t db = out.dig * kSeg2DigStride;
	res.endpoint = cfg.endpoint;
	res.dig = out.dig;
	res.sampleRateHz = cfg.sampleRateHz;

	// 1. Program the DCCG wall-clock DTO before AFMT starts consuming audio.
	if (!programWallDto(hw, out, pixelClockHz)) return res;

	// 2. Program Azalia F0 codec endpoint SADs, speaker allocation, and audio presence/enable.
	if (hw.wrAzaliaSeg2) {
		bool azOk = true;
		uint32_t hotPlug = 0u;
		if (!readAzaliaIndirect(hw, cfg.endpoint, kAzIxHotPlugCtrl, &hotPlug)) {
			azOk = false;
		} else {
			azOk = writeAzaliaIndirect(hw, cfg.endpoint, kAzIxHotPlugCtrl,
			                           hotPlug | kAzHotPlugClockGatingDis);
		}

		uint32_t speaker = 0u;
		if (azOk && readAzaliaIndirect(hw, cfg.endpoint, kAzIxSpeakerAlloc, &speaker)) {
			speaker &= ~(kAzSpeakerAllocMask | kAzSpeakerHdmiConnection |
			             kAzSpeakerDpConnection);
			speaker |= static_cast<uint32_t>(cfg.speakerAlloc) & kAzSpeakerAllocMask;
			speaker |= out.isDp ? kAzSpeakerDpConnection : kAzSpeakerHdmiConnection;
			azOk = writeAzaliaIndirect(hw, cfg.endpoint, kAzIxSpeakerAlloc, speaker);
		} else {
			azOk = false;
		}

		for (uint32_t format = 1u; azOk && format <= 14u; ++format) {
			const ShortAudioDesc *sad = nullptr;
			const uint8_t sadLim = (caps.sadCount > kMaxSads) ? static_cast<uint8_t>(kMaxSads)
			                                                  : caps.sadCount;
			for (uint8_t i = 0u; i < sadLim; ++i) {
				if (caps.sads[i].format == format) {
					sad = &caps.sads[i];
					break;
				}
			}
			uint32_t desc = 0u;
			if (sad) {
				desc = (static_cast<uint32_t>(sad->maxChannels) - 1u) & kAzDescMaxChannelsMask;
				desc |= static_cast<uint32_t>(sad->rateMask) << kAzDescSupportedFreqShift;
				desc |= static_cast<uint32_t>(sad->byte2) << kAzDescByte2Shift;
				if (sad->format == kFormatLpcm) {
					desc |= static_cast<uint32_t>(sad->rateMask) <<
					        kAzDescSupportedFreqStereoShift;
				}
			}
			azOk = writeAzaliaIndirect(hw, cfg.endpoint, kAzIxAudioDesc0 + format - 1u, desc);
		}
		if (azOk) {
			uint32_t hotPlugFinal = 0u;
			azOk = readAzaliaIndirect(hw, cfg.endpoint, kAzIxHotPlugCtrl, &hotPlugFinal);
			if (azOk) {
				azOk = writeAzaliaIndirect(
					hw, cfg.endpoint, kAzIxHotPlugCtrl,
					(hotPlugFinal | kAzHotPlugAudioEnabled) & ~kAzHotPlugClockGatingDis);
			}
		}
		res.azaliaProgrammed = azOk;
	}

	// 3 & 4. HPO DP 2.0/2.1 UHBR audio path (APG0..3 + DP_STREAM_ENC_AUDIO_CONTROL + DP_SYM32_ENC_SDP_AUDIO_CONTROL0).
	if (out.isDp && out.isHpo) {
		const uint32_t se = out.hpoStreamEnc;
		if (se >= kMaxDigInstances) return res;
		const uint32_t hoff = se * rdna4uhbr::kSeg2HpoStride;
		const uint32_t audCtl = hw.rdSeg2(hw.cookie, rdna4uhbr::kSeg2DpStreamEnc0AudioCntl + hoff);
		if (audCtl == 0xffffffffu) return res;
		if (!hw.wrSeg2(hw.cookie, rdna4uhbr::kSeg2DpStreamEnc0AudioCntl + hoff,
		               (audCtl & ~7u) | (cfg.endpoint & 7u))) {
			return res;
		}
		const uint32_t apgMem = hw.rdSeg2(hw.cookie, rdna4uhbr::kSeg2Apg0MemPwr + hoff);
		if (apgMem == 0xffffffffu ||
		    !hw.wrSeg2(hw.cookie, rdna4uhbr::kSeg2Apg0MemPwr + hoff, (apgMem & ~0x30u) | 1u)) {
			return res;
		}
		const uint32_t apgCtl = hw.rdSeg2(hw.cookie, rdna4uhbr::kSeg2Apg0Control + hoff);
		if (apgCtl == 0xffffffffu) return res;
		(void)hw.wrSeg2(hw.cookie, rdna4uhbr::kSeg2Apg0Control + hoff, apgCtl | 2u);
		(void)hw.wrSeg2(hw.cookie, rdna4uhbr::kSeg2Apg0Control + hoff, apgCtl & ~2u);
		const uint32_t apgPkt = hw.rdSeg2(hw.cookie, rdna4uhbr::kSeg2Apg0PacketControl + hoff);
		if (apgPkt != 0xffffffffu) {
			(void)hw.wrSeg2(hw.cookie, rdna4uhbr::kSeg2Apg0PacketControl + hoff, apgPkt | 4u);
		}
		const uint32_t apgCtl2 = hw.rdSeg2(hw.cookie, rdna4uhbr::kSeg2Apg0Control2 + hoff);
		if (apgCtl2 == 0xffffffffu ||
		    !hw.wrSeg2(hw.cookie, rdna4uhbr::kSeg2Apg0Control2 + hoff, apgCtl2 | 1u)) {
			return res;
		}
		res.afmtProgrammed = true;

		const uint32_t sdpAud = hw.rdSeg2(hw.cookie, rdna4uhbr::kSeg2DpSym32Enc0SdpAudio0 + hoff);
		const uint32_t sdpCtl = hw.rdSeg2(hw.cookie, rdna4uhbr::kSeg2DpSym32Enc0SdpCntl + hoff);
		if (sdpAud == 0xffffffffu || sdpCtl == 0xffffffffu) return res;
		if (!hw.wrSeg2(hw.cookie, rdna4uhbr::kSeg2DpSym32Enc0SdpAudio0 + hoff, sdpAud | 0x07u) ||
		    !hw.wrSeg2(hw.cookie, rdna4uhbr::kSeg2DpSym32Enc0SdpCntl + hoff, sdpCtl | 1u)) {
			return res;
		}
		res.dpAudN = kDpSecAudNDefault;
		res.transportProgrammed = true;
		res.ok = true;
		return res;
	}

	// 3. Enable DIG AFMT audio clock, bind AFMT source to endpoint, and configure IEC 60958 + packet ctrl.
	const uint32_t afmtClkPrev = hw.rdSeg2(hw.cookie, kSeg2Dig0AfmtCntl + db);
	if (afmtClkPrev == 0xffffffffu) return res;
	if (!hw.wrSeg2(hw.cookie, kSeg2Dig0AfmtCntl + db, afmtClkPrev | kDigAfmtAudioClockEn)) return res;

	const uint32_t srcPrev = hw.rdSeg2(hw.cookie, kSeg2Afmt0SrcCtrl + db);
	if (srcPrev == 0xffffffffu) return res;
	if (!hw.wrSeg2(hw.cookie, kSeg2Afmt0SrcCtrl + db,
	               (srcPrev & ~kAfmtAudioSrcSelectMask) | (cfg.endpoint & kAfmtAudioSrcSelectMask))) {
		return res;
	}

	uint32_t cs0 = 0u, cs1 = 0u;
	buildIec60958Status(cfg.sampleRateHz, cfg.bitsPerSample, &cs0, &cs1);
	if (!hw.wrSeg2(hw.cookie, kSeg2Afmt0Iec60958_0 + db, cs0)) return res;
	if (!hw.wrSeg2(hw.cookie, kSeg2Afmt0Iec60958_1 + db, cs1)) return res;

	const uint32_t memPwrPrev = hw.rdSeg2(hw.cookie, kSeg2Afmt0MemPwr + db);
	if (memPwrPrev == 0xffffffffu) return res;
	if (!hw.wrSeg2(hw.cookie, kSeg2Afmt0MemPwr + db,
	               (memPwrPrev & ~kAfmtMemPwrForceMask) | kAfmtMemPwrDis)) {
		return res;
	}

	// Enable active channel mask in AFMT_AUDIO_PACKET_CONTROL2 (2ch=0x03, 4ch=0x0f, 6ch=0x3f, 8ch=0xff).
	const uint32_t chPairs = (cfg.channels >= 8u)
	                             ? 0xffu
	                             : ((cfg.channels >= 6u) ? 0x3fu : ((cfg.channels >= 4u) ? 0x0fu : 0x03u));
	const uint32_t pkt2Prev = hw.rdSeg2(hw.cookie, kSeg2Afmt0PktCtrl2 + db);
	if (pkt2Prev == 0xffffffffu) return res;
	const uint32_t pkt2Clear = kAfmtPktCtrl2ChannelMask | kAfmtPktCtrl2LayoutOvr |
	                           kAfmtPktCtrl2_60958OsfOvr;
	if (!hw.wrSeg2(hw.cookie, kSeg2Afmt0PktCtrl2 + db,
	               (pkt2Prev & ~pkt2Clear) | (chPairs << 8))) {
		return res;
	}

	const uint32_t afmtPktPrev = hw.rdSeg2(hw.cookie, kSeg2Afmt0PktCtrl + db);
	if (afmtPktPrev == 0xffffffffu) return res;
	if (!hw.wrSeg2(hw.cookie, kSeg2Afmt0PktCtrl + db,
	               afmtPktPrev | kAfmtAudioSampleSend | kAfmtResetFifoWhenDis | kAfmt60958CsUpdate)) {
		return res;
	}

	const uint32_t info0Prev = hw.rdSeg2(hw.cookie, kSeg2Afmt0InfoCtrl0 + db);
	if (info0Prev != 0xffffffffu) {
		(void)hw.wrSeg2(hw.cookie, kSeg2Afmt0InfoCtrl0 + db, info0Prev | kAfmtAudioInfoUpdate);
	}
	res.afmtProgrammed = true;

	// 4. Configure DP or HDMI transport audio registers.
	if (out.isDp) {
		const uint32_t linkKbps = rdna4aux::linkCodeToRateKbps(dpLinkRateCode);
		const uint64_t symClkHz = linkKbps ? (static_cast<uint64_t>(linkKbps) * 100ULL) : 810000000ULL;
		const DpAudioMN mn = computeDpAudioMN(symClkHz, cfg.sampleRateHz, kDpSecAudNDefault);
		const uint32_t audN = mn.valid ? mn.nAud : kDpSecAudNDefault;
		res.dpAudN = audN;

		if (!hw.wrSeg2(hw.cookie, kSeg2Dp0SecAudN + db, audN & 0x00ffffffu)) return res;
		const uint32_t tsPrev = hw.rdSeg2(hw.cookie, kSeg2Dp0SecTimestamp + db);
		if (tsPrev != 0xffffffffu) {
			(void)hw.wrSeg2(hw.cookie, kSeg2Dp0SecTimestamp + db, tsPrev | kDpSecTimestampModeAuto);
		}
		const uint32_t secPrev = hw.rdSeg2(hw.cookie, kSeg2Dp0SecCntl + db);
		if (secPrev == 0xffffffffu) return res;
		const uint32_t nextSec = secPrev | kDpSecStreamEnable | kDpSecAspEnable |
		                         kDpSecAtpEnable | kDpSecAipEnable;
		if (!hw.wrSeg2(hw.cookie, kSeg2Dp0SecCntl + db, nextSec)) return res;
		res.transportProgrammed = true;
	} else {
		// HDMI TMDS audio: program 32 / 44.1 / 48 kHz ACR N/CTS tables + audio packet & infoframe controls.
		const AcrParams acr32 = computeHdmiAcr(pixelClockHz, 32000u);
		const AcrParams acr44 = computeHdmiAcr(pixelClockHz, 44100u);
		const AcrParams acr48 = computeHdmiAcr(pixelClockHz, 48000u);
		const AcrParams acrActive = computeHdmiAcr(pixelClockHz, cfg.sampleRateHz);
		if (!acr32.valid || !acr44.valid || !acr48.valid || !acrActive.valid) return res;
		res.acrN = acrActive.n;
		res.acrCts = acrActive.cts;

		if (!hw.wrSeg2(hw.cookie, kSeg2Dig0HdmiAcr32_0 + db,
		               (acr32.cts & kHdmiAcrCtsMask) << kHdmiAcrCtsShift)) return res;
		if (!hw.wrSeg2(hw.cookie, kSeg2Dig0HdmiAcr32_1 + db, acr32.n & kHdmiAcrNMask)) return res;
		if (!hw.wrSeg2(hw.cookie, kSeg2Dig0HdmiAcr44_0 + db,
		               (acr44.cts & kHdmiAcrCtsMask) << kHdmiAcrCtsShift)) return res;
		if (!hw.wrSeg2(hw.cookie, kSeg2Dig0HdmiAcr44_1 + db, acr44.n & kHdmiAcrNMask)) return res;
		if (!hw.wrSeg2(hw.cookie, kSeg2Dig0HdmiAcr48_0 + db,
		               (acr48.cts & kHdmiAcrCtsMask) << kHdmiAcrCtsShift)) return res;
		if (!hw.wrSeg2(hw.cookie, kSeg2Dig0HdmiAcr48_1 + db, acr48.n & kHdmiAcrNMask)) return res;

		const uint32_t acrCtrlPrev = hw.rdSeg2(hw.cookie, kSeg2Dig0HdmiAcrPktCtrl + db);
		if (acrCtrlPrev == 0xffffffffu) return res;
		const uint32_t nextAcrCtrl = (acrCtrlPrev & ~(kHdmiAcrSourceSw | kHdmiAcrSelectMask)) |
		                             kHdmiAcrAutoSend | kHdmiAcrSourceHw | kHdmiAcrAudioPriority;
		if (!hw.wrSeg2(hw.cookie, kSeg2Dig0HdmiAcrPktCtrl + db, nextAcrCtrl)) return res;

		const uint32_t audPktPrev = hw.rdSeg2(hw.cookie, kSeg2Dig0HdmiAudPktCtrl + db);
		if (audPktPrev == 0xffffffffu) return res;
		const uint32_t nextAudPkt = (audPktPrev & ~kHdmiAudioDelayEnMask) | kHdmiAudioDelayEnVal;
		if (!hw.wrSeg2(hw.cookie, kSeg2Dig0HdmiAudPktCtrl + db, nextAudPkt)) return res;

		const uint32_t infoPrev = hw.rdSeg2(hw.cookie, kSeg2Dig0HdmiInfoCtrl0 + db);
		if (infoPrev == 0xffffffffu) return res;
		if (!hw.wrSeg2(hw.cookie, kSeg2Dig0HdmiInfoCtrl0 + db,
		               infoPrev | kHdmiAudioInfoSend | kHdmiAudioInfoCont)) {
			return res;
		}
		res.transportProgrammed = true;
	}

	res.ok = res.afmtProgrammed && res.transportProgrammed;
	return res;
}

// Clean teardown of display audio on modeset, DPMS off, sleep, or driver stop.
// Never disables DP_SEC_STREAM_ENABLE (shared with DSC PPS / HDR10 / VRR) or non-audio GSP bits.
inline bool disableDisplayAudio(const AudioHw &hw, const rdna4aux::ActiveOutput &out, uint32_t endpoint) {
	if (!hw.rdSeg2 || !hw.wrSeg2 || !out.found || out.dig >= kMaxDigInstances) return false;
	const uint32_t db = out.dig * kSeg2DigStride;
	bool ok = true;

	if (out.isDp && out.isHpo) {
		const uint32_t se = out.hpoStreamEnc;
		if (se < kMaxDigInstances) {
			const uint32_t hoff = se * rdna4uhbr::kSeg2HpoStride;
			const uint32_t seClk = hw.rdSeg2(hw.cookie, rdna4uhbr::kSeg2DpStreamEnc0ClkCntl + hoff);
			const bool seClocked = seClk != 0xffffffffu && (seClk & 1u) != 0u &&
			                       ((seClk & 0x00110u) == 0u || (seClk & 0x11000u) == 0x11000u);
			if (seClocked) {
				const uint32_t sdpAud = hw.rdSeg2(hw.cookie, rdna4uhbr::kSeg2DpSym32Enc0SdpAudio0 + hoff);
				if (sdpAud != 0xffffffffu) {
					ok = hw.wrSeg2(hw.cookie, rdna4uhbr::kSeg2DpSym32Enc0SdpAudio0 + hoff, sdpAud & ~0x0fu) && ok;
				}
				const uint32_t apgCtl2 = hw.rdSeg2(hw.cookie, rdna4uhbr::kSeg2Apg0Control2 + hoff);
				if (apgCtl2 != 0xffffffffu) {
					ok = hw.wrSeg2(hw.cookie, rdna4uhbr::kSeg2Apg0Control2 + hoff, apgCtl2 & ~1u) && ok;
				}
			}
		}
		if (hw.wrAzaliaSeg2 && endpoint < kMaxAzaliaEndpoints) {
			(void)writeAzaliaIndirect(hw, endpoint, kAzIxHotPlugCtrl, 0u);
		}
		return ok;
	}

	// HDMI 2.1 FRL runs through HPO rather than DIO; never touch unclocked DIO
	// HDMI/AFMT registers when out.isHpo is set or live PHY_MUX selects HDMI FRL
	// with DIO FE SYMCLK disabled.
	if (!out.isDp) {
		constexpr uint32_t kSeg2PhyMux0Ctrl    = 0x179au;
		constexpr uint32_t kSeg2PhyMuxStride   = 0x0003u;
		constexpr uint32_t kPhyMuxEncTypeMask  = 0x00000003u;
		constexpr uint32_t kPhyMuxEncHdmiFrl   = 1u;
		bool skipDioForFrl = out.isHpo;
		if (!skipDioForFrl && out.link < kMaxDigInstances) {
			const uint32_t mux = hw.rdSeg2(hw.cookie, kSeg2PhyMux0Ctrl + out.link * kSeg2PhyMuxStride);
			if (mux != 0xffffffffu && (mux & kPhyMuxEncTypeMask) == kPhyMuxEncHdmiFrl) {
				const uint32_t feSym = hw.rdSeg1
					? hw.rdSeg1(hw.cookie, rdna4modeset::kSeg1SymClkAClkEn + out.dig)
					: 0u;
				if (feSym == 0xffffffffu || (feSym & 0x10u) == 0u) {
					skipDioForFrl = true;
				}
			}
		}
		if (skipDioForFrl) {
			if (hw.wrAzaliaSeg2 && endpoint < kMaxAzaliaEndpoints) {
				(void)writeAzaliaIndirect(hw, endpoint, kAzIxHotPlugCtrl, 0u);
			}
			return ok;
		}
	}

	if (out.isDp) {
		const uint32_t secPrev = hw.rdSeg2(hw.cookie, kSeg2Dp0SecCntl + db);
		if (secPrev != 0xffffffffu) {
			ok = hw.wrSeg2(hw.cookie, kSeg2Dp0SecCntl + db, secPrev & ~kDpSecAudioBitsMask) && ok;
		}
	} else {
		const uint32_t infoPrev = hw.rdSeg2(hw.cookie, kSeg2Dig0HdmiInfoCtrl0 + db);
		if (infoPrev != 0xffffffffu) {
			ok = hw.wrSeg2(hw.cookie, kSeg2Dig0HdmiInfoCtrl0 + db,
			               infoPrev & ~(kHdmiAudioInfoSend | kHdmiAudioInfoCont)) && ok;
		}
		const uint32_t acrPrev = hw.rdSeg2(hw.cookie, kSeg2Dig0HdmiAcrPktCtrl + db);
		if (acrPrev != 0xffffffffu) {
			ok = hw.wrSeg2(hw.cookie, kSeg2Dig0HdmiAcrPktCtrl + db,
			               acrPrev & ~kHdmiAcrAutoSend) && ok;
		}
	}

	const uint32_t afmtPktPrev = hw.rdSeg2(hw.cookie, kSeg2Afmt0PktCtrl + db);
	if (afmtPktPrev != 0xffffffffu) {
		ok = hw.wrSeg2(hw.cookie, kSeg2Afmt0PktCtrl + db,
		               (afmtPktPrev & ~kAfmtAudioSampleSend) | kAfmtResetFifoWhenDis) && ok;
	}

	if (hw.wrAzaliaSeg2 && endpoint < kMaxAzaliaEndpoints) {
		(void)writeAzaliaIndirect(hw, endpoint, kAzIxHotPlugCtrl, 0u);
	}
	return ok;
}

// Format supported sample rates as a comma-separated ASCII string for IORegistry telemetry.
inline void formatSampleRates(uint8_t rateMask, char *buf, size_t cap) {
	if (!buf || cap == 0u) return;
	buf[0] = '\0';
	static constexpr struct { uint8_t bit; const char *label; } kRates[] = {
		{ kRateBit32k,   "32000"  },
		{ kRateBit44k1,  "44100"  },
		{ kRateBit48k,   "48000"  },
		{ kRateBit88k2,  "88200"  },
		{ kRateBit96k,   "96000"  },
		{ kRateBit176k4, "176400" },
		{ kRateBit192k,  "192000" },
	};
	size_t used = 0u;
	for (size_t i = 0u; i < sizeof(kRates) / sizeof(kRates[0]); ++i) {
		if ((rateMask & kRates[i].bit) == 0u) continue;
		const char *s = kRates[i].label;
		const size_t slen = strlen(s);
		const size_t sep = (used > 0u) ? 1u : 0u;
		if (used + sep + slen + 1u > cap) break;
		if (sep) buf[used++] = ',';
		memcpy(buf + used, s, slen);
		used += slen;
		buf[used] = '\0';
	}
	if (used == 0u && cap >= 5u) {
		memcpy(buf, "none", 5u);
	}
}

struct AudioRateCache {
	bool valid { false };
	uint32_t requestedRateHz { 0u };
	uint32_t requestedChannels { 0u };
	uint32_t requestedEndpoint { 0xFFFFFFFFu };
};

inline bool recordAudioRateRequest(AudioRateCache &cache,
                                   uint32_t rateHz,
                                   uint32_t channels,
                                   uint32_t endpoint) {
	if (rateBitForHz(rateHz) == 0u ||
	    channels < 2u || channels > 8u || (channels & 1u) != 0u) {
		return false;
	}
	if (endpoint != 0xFFFFFFFFu && endpoint >= kMaxAzaliaEndpoints) {
		return false;
	}
	cache.valid = true;
	cache.requestedRateHz = rateHz;
	cache.requestedChannels = channels;
	cache.requestedEndpoint = endpoint;
	return true;
}

inline bool shouldReplayAudioRate(const AudioRateCache &cache,
                                  bool gateEnabled,
                                  bool outputFound,
                                  const EdidAudioCaps &caps,
                                  uint32_t activeEndpoint,
                                  uint32_t *outEndpoint = nullptr) {
	if (!cache.valid || !gateEnabled || !outputFound || !caps.audioSupported) {
		return false;
	}
	const uint8_t rateBit = rateBitForHz(cache.requestedRateHz);
	if (rateBit == 0u || (caps.lpcmRateMask & rateBit) == 0u) {
		return false;
	}
	if (cache.requestedChannels < 2u || cache.requestedChannels > 8u ||
	    (cache.requestedChannels & 1u) != 0u ||
	    cache.requestedChannels > caps.maxChannels) {
		return false;
	}
	const uint32_t ep =
	    (cache.requestedEndpoint == 0xFFFFFFFFu) ? activeEndpoint : cache.requestedEndpoint;
	if (ep != activeEndpoint || ep >= kMaxAzaliaEndpoints) {
		return false;
	}
	if (outEndpoint) *outEndpoint = ep;
	return true;
}

}  // namespace rdna4audio
