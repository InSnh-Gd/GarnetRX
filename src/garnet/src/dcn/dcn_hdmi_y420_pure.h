// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_hdmi_y420_pure.h: Freestanding CTA-861 EDID YCbCr 4:2:0 parser (Y420VDB 0x0E,
// Y420CMDB 0x0F, HF-VSDB/HF-SCDB DC_30/36/48bit_420), HDMI TMDS pixel-encoding
// planner, and verified DCN 4.01 hardware programming helpers (MPC_OUT_CSC, OPP FMT,
// OPTC_DATA_FORMAT, OTG_H_TIMING_DIV_MODE, DCCG OTG_PIXEL_RATE_DIV).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "dcn41_hazard_pure.h"
#include "edid_modes_pure.h"

namespace rdna4hdmi420 {

// Boot-arg `garnet-hdmi-y420` (default ON unless explicitly set to 0).
inline bool boot_arg_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

constexpr uint32_t kHdmi14TmdsMaxKhz       = 340000u;
constexpr uint32_t kHdmi20TmdsMaxKhz       = 600000u;
constexpr uint32_t kMaxSinglePipe420Width  = 4096u; // DML2_MAX_FMT_420_BUFFER_WIDTH
constexpr uint32_t kMaxTrackedY420Vics     = 32u;
constexpr uint32_t kMaxCtaVdbSvds          = 64u;

// AtomBIOS / DMUB SET_PIXEL_CLOCK v1.7 miscinfo bit (atomfirmware.h).
constexpr uint8_t  kDmubPixClkMiscYuv420   = 0x04u; // PIXEL_CLOCK_V7_MISC_YUV420_MODE

// ---- Verified DCN 4.01 register offsets & bitfields (Linux dcn_4_1_0_offset.h / _sh_mask.h) ----
// All offsets verified inside src/dcn41/dcn41_allow_ranges.h; ODM_MEM_PWR_CTRL2 is never touched.

// Segment 1 (BASE_IDX 1, default 0x00c0; allow range 0x0100..0x017e)
constexpr uint32_t kSeg1DentistDispclkCntl     = 0x0064u; // DENTIST_DISPCLK_CNTL
constexpr uint32_t kDentistDispclkChgDoneBit   = (1u << 19);
constexpr uint32_t kSeg1OtgPixRateDiv          = 0x006fu; // OTG_PIXEL_RATE_DIV

// Segment 2 (BASE_IDX 2, default 0x34c0; allow ranges FMT0..OPP 0x4cfc..0x4e63, ODM0..OTG3 0x4f8a..0x51e1)
constexpr uint32_t kSeg2Fmt0Control            = 0x1840u; // FMT0_FMT_CONTROL (stride 0x5a)
constexpr uint32_t kSeg2Fmt0ClampCntl          = 0x1845u; // FMT0_FMT_CLAMP_CNTL
constexpr uint32_t kSeg2Fmt0Map420MemCtrl      = 0x1847u; // FMT0_FMT_MAP420_MEMORY_CONTROL
constexpr uint32_t kSeg2Fmt0422Ctrl            = 0x1849u; // FMT0_FMT_422_CONTROL
constexpr uint32_t kSeg2FmtStride              = 0x005au;

constexpr uint32_t kFmtPixelEncodingShift      = 16u;
constexpr uint32_t kFmtPixelEncodingMask       = 0x00030000u; // 0=RGB/444, 1=422, 2=420
constexpr uint32_t kFmtSubsamplingModeShift    = 18u;
constexpr uint32_t kFmtSubsamplingModeMask     = 0x000C0000u; // 0=bypass, 2=3-tap average
constexpr uint32_t kFmtSubsamplingOrderMask    = 0x00100000u;
constexpr uint32_t kFmtCbCrBitRedBypassBit     = 0x00200000u; // bit 21: 1 for YCbCr420
constexpr uint32_t kFmtControlY420ClearMask    = kFmtPixelEncodingMask | kFmtSubsamplingModeMask |
                                                 kFmtSubsamplingOrderMask | kFmtCbCrBitRedBypassBit;
constexpr uint32_t kFmtControlY420SetBits      = (2u << kFmtPixelEncodingShift) |
                                                 (2u << kFmtSubsamplingModeShift) |
                                                 kFmtCbCrBitRedBypassBit;

constexpr uint32_t kFmtClampDataEnBit          = 0x00000001u;
constexpr uint32_t kFmtClampColorFmtShift      = 16u;
constexpr uint32_t kFmtClampColorFmtMask       = 0x00070000u; // 0=full/6bpc, 1=8bpc, 2=10bpc, 3=12bpc
constexpr uint32_t kFmtClampClearMask          = kFmtClampDataEnBit | kFmtClampColorFmtMask;

constexpr uint32_t kFmtMap420PwrForceMask      = 0x00000003u; // 0 = power on
constexpr uint32_t kFmt422LeftEdgeExtraMask    = 0x00000001u;

constexpr uint32_t kSeg2Optc0DataFmt           = 0x1accu; // ODM0_OPTC_DATA_FORMAT_CONTROL (stride 0x10)
constexpr uint32_t kSeg2OdmStride              = 0x0010u;
constexpr uint32_t kOptcDataFmtMask            = 0x00000003u; // 0=RGB/444, 1=422, 2=420

constexpr uint32_t kSeg2Otg0HTimingCntl        = 0x1b2eu; // OTG0_OTG_H_TIMING_CNTL (stride 0x80)
constexpr uint32_t kSeg2OtgStride              = 0x0080u;
constexpr uint32_t kOtgHTimingDivModeMask      = 0x00000003u; // 0=1px/clk, 1=2px/clk (Y420 or 2:1 ODM)
constexpr uint32_t kOtgHTimingDivModeManualBit = 0x00000100u; // bit 8: OTG_H_TIMING_DIV_MODE_MANUAL
constexpr uint32_t kOtgHTimingCntlRestoreMask  = kOtgHTimingDivModeMask | kOtgHTimingDivModeManualBit;

constexpr uint32_t kDigFifoPixPerCycleShift    = 8u;
constexpr uint32_t kDigFifoPixPerCycleMask     = 0x00000300u; // 0=1px/clk, 1=2px/clk

// Segment 3 (BASE_IDX 3, default 0x9000; allow range MPC..MPC 0x92b2..0x935c)
constexpr uint32_t kSeg3MpcOutCscCoefFormat    = 0x030au; // MPC_OUT_CSC_COEF_FORMAT (bit pipe = 0 -> S2.13)
constexpr uint32_t kSeg3MpcOut0CscMode         = 0x030bu; // MPC_OUT0_CSC_MODE (stride 0x0d)
constexpr uint32_t kSeg3MpcOut0CscRamaBase     = 0x030cu; // MPC_OUT0_CSC_C11_C12_A..C33_C34_A (6 dwords)
constexpr uint32_t kSeg3MpcOut0CscRambBase     = 0x0312u; // MPC_OUT0_CSC_C11_C12_B..C33_C34_B (6 dwords)
constexpr uint32_t kSeg3MpcOutCscStride        = 0x000du;

constexpr uint32_t kMpcOcscModeMask            = 0x00000003u;
constexpr uint32_t kMpcOcscModeCurrentShift    = 7u;
constexpr uint32_t kMpcOcscModeCurrentMask     = 0x00000180u;
constexpr uint32_t kMpcOcscDisable             = 0u;
constexpr uint32_t kMpcOcscCoefA               = 1u;
constexpr uint32_t kMpcOcscCoefB               = 2u;

// Verified AMD DC S2.13 Output CSC matrices (drivers/gpu/drm/amd/display/dc/core/dc_hw_sequencer.c).
// Channel order is [Cr, Y, Cb] <- [R, G, B, offset], full-range RGB -> limited-range YCbCr.
static constexpr uint16_t kOcscBt709Limited[12] = {
	0x0E04u, 0xF345u, 0xFEB7u, 0x1004u,
	0x05D3u, 0x1399u, 0x01FAu, 0x0201u,
	0xFCCAu, 0xF533u, 0x0E04u, 0x1004u,
};

static constexpr uint16_t kOcscBt2020Limited[12] = {
	0x0E04u, 0xF31Du, 0xFEDFu, 0x1004u,
	0x0733u, 0x1294u, 0x01A0u, 0x0201u,
	0xFC16u, 0xF5E6u, 0x0E04u, 0x1004u,
};

constexpr uint32_t otg_tmds_div_bit(uint32_t otg) {
	return (otg < 4u) ? (1u << (otg * 5u)) : 0u;
}

constexpr uint32_t fmt_clamp_color_format_for_bpc(uint8_t bpc) {
	if (bpc >= 12u) return 3u;
	if (bpc >= 10u) return 2u;
	return 1u;
}

// ---- CTA-861 EDID YCbCr 4:2:0 capability parsing ----

struct HdmiY420Caps {
	bool    valid { false };
	bool    ycbcr420Supported { false };
	bool    dc30bit420 { false }; // HF-VSDB / HF-SCDB byte 7 bit 0
	bool    dc36bit420 { false }; // HF-VSDB / HF-SCDB byte 7 bit 1
	bool    dc48bit420 { false }; // HF-VSDB / HF-SCDB byte 7 bit 2
	bool    y420CmdbAllSvds { false };
	uint8_t y420OnlyVics[kMaxTrackedY420Vics] {};
	uint8_t y420OnlyCount { 0u };
	uint8_t y420AlsoVics[kMaxTrackedY420Vics] {};
	uint8_t y420AlsoCount { 0u };
};

namespace detail {

inline bool vic_list_contains(const uint8_t *list, uint8_t count, uint8_t vic) {
	for (uint8_t i = 0u; i < count; ++i) {
		if (list[i] == vic) return true;
	}
	return false;
}

inline void vic_list_add_unique(uint8_t *list, uint8_t *count, uint8_t cap, uint8_t vic) {
	if (!list || !count || vic == 0u || vic_list_contains(list, *count, vic)) return;
	if (*count < cap) {
		list[*count] = vic;
		*count = static_cast<uint8_t>(*count + 1u);
	}
}

inline uint8_t decode_cta_svd_vic(uint8_t svd) {
	return (svd >= 129u && svd <= 192u) ? static_cast<uint8_t>(svd & 0x7Fu) : svd;
}

} // namespace detail

// Parse CTA-861 Y420VDB (ext tag 0x0E), Y420CMDB (ext tag 0x0F), and HF-VSDB/HF-SCDB
// 4:2:0 deep-color bits (DC_30bit_420, DC_36bit_420, DC_48bit_420) across all CTA blocks.
inline bool parse_cta_y420_caps(const uint8_t *edid, size_t len, HdmiY420Caps *out) {
	if (!out) return false;
	*out = HdmiY420Caps {};
	if (!edid || len < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(edid)) {
		return false;
	}
	out->valid = true;

	size_t blockIndices[rdna4edidmodes::MaxBlocks] {};
	const size_t validBlocks = rdna4edidmodes::readExtensions(edid, len, blockIndices);

	uint8_t allVdbVics[kMaxCtaVdbSvds] {};
	uint8_t allVdbCount = 0u;
	uint8_t rawY420VdbVics[kMaxTrackedY420Vics] {};
	uint8_t rawY420VdbCount = 0u;

	for (size_t b = 1u; b < validBlocks; ++b) {
		const uint8_t *ext = edid + blockIndices[b] * rdna4edidmodes::BlockSize;
		if (ext[0] != 0x02u || !rdna4edidmodes::blockChecksumOk(ext)) continue;
		const size_t dtdStart = ext[2];
		if (dtdStart <= 4u || dtdStart > rdna4edidmodes::BlockSize - 1u) continue;

		// Pass 1 in this CTA block: collect Video Data Block SVDs in order (for Y420CMDB indexing).
		uint8_t blockSvds[kMaxCtaVdbSvds] {};
		uint8_t blockSvdCount = 0u;
		size_t pos = 4u;
		while (pos < dtdStart) {
			const uint8_t hdr = ext[pos];
			const uint8_t tag = static_cast<uint8_t>((hdr >> 5) & 0x07u);
			const size_t dbLen = static_cast<size_t>(hdr & 0x1Fu);
			if (pos + 1u + dbLen > dtdStart) break;
			if (tag == 2u) {
				for (size_t i = 0u; i < dbLen; ++i) {
					const uint8_t vic = detail::decode_cta_svd_vic(ext[pos + 1u + i]);
					if (blockSvdCount < kMaxCtaVdbSvds) {
						blockSvds[blockSvdCount++] = vic;
					}
					detail::vic_list_add_unique(allVdbVics, &allVdbCount, kMaxCtaVdbSvds, vic);
				}
			}
			pos += 1u + dbLen;
		}

		// Pass 2 in this CTA block: parse Y420VDB, Y420CMDB, and HF-VSDB/HF-SCDB 4:2:0 deep-color bits.
		pos = 4u;
		while (pos < dtdStart) {
			const uint8_t hdr = ext[pos];
			const uint8_t tag = static_cast<uint8_t>((hdr >> 5) & 0x07u);
			const size_t dbLen = static_cast<size_t>(hdr & 0x1Fu);
			if (pos + 1u + dbLen > dtdStart) break;

			if (tag == 3u && dbLen >= 7u &&
			    rdna4edidmodes::readLe24(ext + pos + 1u) == 0xC45DD8u) {
				// HDMI Forum VSDB byte 7 = ext[pos + 7] (body[3]): DC_30/36/48bit_420 in bits [2:0].
				const uint8_t b7 = ext[pos + 7u];
				if ((b7 & 0x01u) != 0u) out->dc30bit420 = true;
				if ((b7 & 0x02u) != 0u) out->dc36bit420 = true;
				if ((b7 & 0x04u) != 0u) out->dc48bit420 = true;
			} else if (tag == 7u && dbLen >= 1u) {
				const uint8_t extTag = ext[pos + 1u];
				if (extTag == 0x79u && dbLen >= 7u) {
					// CTA-861-H HF-SCDB: 2 reserved bytes, then the HF-VSDB body; body[3] = ext[pos + 7].
					const uint8_t b5 = ext[pos + 7u];
					if ((b5 & 0x01u) != 0u) out->dc30bit420 = true;
					if ((b5 & 0x02u) != 0u) out->dc36bit420 = true;
					if ((b5 & 0x04u) != 0u) out->dc48bit420 = true;
				} else if (extTag == 0x0Eu && dbLen >= 2u) {
					// CTA-861 Y420VDB (VICs supporting YCbCr 4:2:0).
					for (size_t i = 1u; i < dbLen; ++i) {
						const uint8_t vic = detail::decode_cta_svd_vic(ext[pos + 1u + i]);
						if (vic != 0u) {
							detail::vic_list_add_unique(rawY420VdbVics, &rawY420VdbCount,
							                            kMaxTrackedY420Vics, vic);
							out->ycbcr420Supported = true;
						}
					}
				} else if (extTag == 0x0Fu) {
					// CTA-861 Y420CMDB (bitmap over VDB SVDs; empty dbLen == 1 means all SVDs).
					if (dbLen == 1u) {
						out->y420CmdbAllSvds = true;
						if (blockSvdCount > 0u) out->ycbcr420Supported = true;
						for (uint8_t s = 0u; s < blockSvdCount; ++s) {
							detail::vic_list_add_unique(out->y420AlsoVics, &out->y420AlsoCount,
							                            kMaxTrackedY420Vics, blockSvds[s]);
						}
					} else {
						const size_t mapBytes = dbLen - 1u;
						for (size_t byteIdx = 0u; byteIdx < mapBytes; ++byteIdx) {
							const uint8_t mask = ext[pos + 2u + byteIdx];
							if (mask == 0u) continue;
							for (uint8_t bit = 0u; bit < 8u; ++bit) {
								if ((mask & (1u << bit)) == 0u) continue;
								const size_t svdIdx = byteIdx * 8u + bit;
								if (svdIdx < blockSvdCount && blockSvds[svdIdx] != 0u) {
									detail::vic_list_add_unique(out->y420AlsoVics, &out->y420AlsoCount,
									                            kMaxTrackedY420Vics, blockSvds[svdIdx]);
									out->ycbcr420Supported = true;
								}
							}
						}
					}
				}
			}
			pos += 1u + dbLen;
		}
	}

	// Per CTA-861-G, a VIC listed in BOTH VDB and Y420VDB supports RGB as well as Y420;
	// only VICs listed exclusively in Y420VDB are strictly Y420-only.
	for (uint8_t i = 0u; i < rawY420VdbCount; ++i) {
		const uint8_t vic = rawY420VdbVics[i];
		if (detail::vic_list_contains(allVdbVics, allVdbCount, vic)) {
			detail::vic_list_add_unique(out->y420AlsoVics, &out->y420AlsoCount, kMaxTrackedY420Vics, vic);
		} else {
			detail::vic_list_add_unique(out->y420OnlyVics, &out->y420OnlyCount, kMaxTrackedY420Vics, vic);
		}
	}
	return true;
}

enum class TimingY420Support : uint8_t {
	None     = 0u, // Timing only supports RGB 4:4:4
	AlsoY420 = 1u, // Timing supports RGB 4:4:4 and also YCbCr 4:2:0 (Y420CMDB or 4K@50/60 fallback)
	Y420Only = 2u, // Timing is listed exclusively in Y420VDB (sink requires YCbCr 4:2:0)
};

inline bool is_standard_4k50_60_timing(const rdna4edidmodes::DetailedTiming &t) {
	if (t.interlaced || t.height != 2160u) return false;
	if (t.width != 3840u && t.width != 4096u) return false;
	const uint32_t mhz = t.refreshMilliHz();
	return mhz >= 48000u && mhz <= 62000u;
}

inline TimingY420Support classify_timing_y420(const rdna4edidmodes::DetailedTiming &t,
                                              const HdmiY420Caps &caps) {
	if (!caps.valid || !caps.ycbcr420Supported) return TimingY420Support::None;
	const uint8_t vic = rdna4edidmodes::matchCtaVic(t);
	if (vic != 0u) {
		if (detail::vic_list_contains(caps.y420OnlyVics, caps.y420OnlyCount, vic)) {
			return TimingY420Support::Y420Only;
		}
		if (detail::vic_list_contains(caps.y420AlsoVics, caps.y420AlsoCount, vic)) {
			return TimingY420Support::AlsoY420;
		}
	}
	if (is_standard_4k50_60_timing(t)) {
		return TimingY420Support::AlsoY420;
	}
	return TimingY420Support::None;
}

// DCN 4.01 single-pipe FMT 4:2:0 horizontal subsampling invariants:
// progressive, width <= 4096 (DML2_MAX_FMT_420_BUFFER_WIDTH), even H timing & even height.
inline bool timing_supports_dcn41_y420(const rdna4edidmodes::DetailedTiming &t) {
	if (t.interlaced) return false;
	if (t.width < 640u || t.width > kMaxSinglePipe420Width || t.height < 480u) return false;
	if (t.hBlank == 0u || t.vBlank == 0u) return false;
	if (((t.width | t.hBlank | t.hSyncOffset | t.hSyncWidth) & 1u) != 0u) return false;
	if ((t.height & 1u) != 0u) return false;
	return true;
}

inline bool y420_deep_color_supported(const HdmiY420Caps &caps, uint8_t bpc) {
	if (bpc == 8u) return true;
	if (bpc == 10u) return caps.dc30bit420;
	if (bpc == 12u) return caps.dc36bit420;
	return false;
}

// HDMI TMDS character clock rate (kHz) for RGB 4:4:4 vs YCbCr 4:2:0.
//   RGB 4:4:4:  8bpc -> 1.0x, 10bpc -> 1.25x, 12bpc -> 1.5x
//   YCbCr 4:2:0: 8bpc -> 0.5x, 10bpc -> 0.625x, 12bpc -> 0.75x
inline uint32_t tmds_char_rate_khz(uint32_t pixelClockKhz, uint8_t bpc, bool isYCbCr420) {
	if (pixelClockKhz == 0u || (bpc != 8u && bpc != 10u && bpc != 12u)) return 0u;
	if (isYCbCr420) {
		return static_cast<uint32_t>(
		    (static_cast<uint64_t>(pixelClockKhz) * static_cast<uint64_t>(bpc) + 15ULL) / 16ULL);
	}
	return static_cast<uint32_t>(
	    (static_cast<uint64_t>(pixelClockKhz) * static_cast<uint64_t>(bpc) + 7ULL) / 8ULL);
}

struct TmdsEncodingPlan {
	bool              ok { false };
	bool              useYCbCr420 { false };
	uint32_t          tmdsCharRateKhz { 0u };
	bool              scrambling { false };
	bool              clockRatio1to40 { false };
	TimingY420Support timingSupport { TimingY420Support::None };
};

// Pure HDMI TMDS pixel-encoding planner:
//   - Always prefers RGB 4:4:4 whenever the mode is not Y420-only AND RGB TMDS char rate
//     fits within `sinkMaxTmdsKhz` (capped to 340 MHz when SCDC is unavailable).
//   - Selects YCbCr 4:2:0 ONLY when:
//       (a) mode is Y420-only (Y420VDB), OR
//       (b) RGB 4:4:4 exceeds the effective TMDS ceiling AND sink advertises Y420 for this timing
//     AND `allowY420` is enabled AND `isHdmi` (never DVI) AND DCN 4.01 4:2:0 geometry/deep-color
//     invariants hold AND half-rate TMDS char rate fits within the effective TMDS ceiling.
inline TmdsEncodingPlan plan_tmds_encoding(const rdna4edidmodes::DetailedTiming &target,
                                           uint32_t pixelClockKhz,
                                           uint8_t bpc,
                                           bool isHdmi,
                                           uint32_t sinkMaxTmdsKhz,
                                           bool scdcReady,
                                           const HdmiY420Caps &y420,
                                           bool allowY420 = true) {
	TmdsEncodingPlan out {};
	if (pixelClockKhz == 0u || sinkMaxTmdsKhz == 0u || (bpc != 8u && bpc != 10u && bpc != 12u)) {
		return out;
	}
	if (!isHdmi && bpc != 8u) return out;

	uint32_t ceilingKhz = sinkMaxTmdsKhz;
	if (ceilingKhz > kHdmi20TmdsMaxKhz) ceilingKhz = kHdmi20TmdsMaxKhz;
	if (!scdcReady && ceilingKhz > kHdmi14TmdsMaxKhz) ceilingKhz = kHdmi14TmdsMaxKhz;

	const TimingY420Support sup = isHdmi ? classify_timing_y420(target, y420) : TimingY420Support::None;
	out.timingSupport = sup;

	// Prefer RGB 4:4:4 whenever supported by the sink and within TMDS ceiling.
	if (sup != TimingY420Support::Y420Only) {
		const uint32_t rgbTmdsKhz = tmds_char_rate_khz(pixelClockKhz, bpc, false);
		if (rgbTmdsKhz > 0u && rgbTmdsKhz <= ceilingKhz) {
			out.ok = true;
			out.useYCbCr420 = false;
			out.tmdsCharRateKhz = rgbTmdsKhz;
			out.scrambling = isHdmi && (rgbTmdsKhz > kHdmi14TmdsMaxKhz);
			out.clockRatio1to40 = out.scrambling;
			return out;
		}
	}

	// YCbCr 4:2:0 path (Y420-only timing or RGB exceeded TMDS ceiling).
	if (allowY420 && isHdmi && sup != TimingY420Support::None &&
	    timing_supports_dcn41_y420(target) && y420_deep_color_supported(y420, bpc)) {
		const uint32_t y420TmdsKhz = tmds_char_rate_khz(pixelClockKhz, bpc, true);
		if (y420TmdsKhz > 0u && y420TmdsKhz <= ceilingKhz) {
			out.ok = true;
			out.useYCbCr420 = true;
			out.tmdsCharRateKhz = y420TmdsKhz;
			out.scrambling = (y420TmdsKhz > kHdmi14TmdsMaxKhz);
			out.clockRatio1to40 = out.scrambling;
			return out;
		}
	}
	return out;
}

// Effective pixel-clock ceiling (kHz) for HDMI TMDS timing-range / mode-table admission:
// doubles the TMDS ceiling (capped at 600 MHz single-pipe HDMI 2.0 4K@60Hz) ONLY when
// YCbCr 4:2:0 is supported by the sink and enabled, while preserving Type-1 DP++ (165 MHz ->
// 330 MHz max pixel clock only if sink also declares Y420, still rejecting 594 MHz 4K@60Hz!).
inline uint32_t effective_tmds_max_pixel_clock_khz(uint32_t maxTmdsClockKhz,
                                                   bool isHdmi,
                                                   bool y420Supported,
                                                   bool allowY420) {
	if (maxTmdsClockKhz == 0u) return 0u;
	uint32_t eff = maxTmdsClockKhz;
	if (eff > kHdmi20TmdsMaxKhz) eff = kHdmi20TmdsMaxKhz;
	if (allowY420 && isHdmi && y420Supported) {
		const uint32_t doubled = (eff <= (kHdmi20TmdsMaxKhz / 2u)) ? (eff * 2u) : kHdmi20TmdsMaxKhz;
		if (doubled > eff) eff = doubled;
	}
	return eff;
}

// ---- DCN 4.01 Hardware Register Programming & Atomic Rollback for YCbCr 4:2:0 ----

struct PipeY420Snapshot {
	bool     valid { false };
	uint32_t mpcCoefFmt { 0xFFFFFFFFu };
	uint32_t mpcCscMode { 0xFFFFFFFFu };
	uint32_t fmtControl { 0xFFFFFFFFu };
	uint32_t fmtClampCntl { 0xFFFFFFFFu };
	uint32_t fmtMap420MemCtrl { 0xFFFFFFFFu };
	uint32_t fmt422Ctrl { 0xFFFFFFFFu };
	uint32_t optcDataFmt { 0xFFFFFFFFu };
	uint32_t otgHTimingCntl { 0xFFFFFFFFu };
	uint32_t otgPixRateDiv { 0xFFFFFFFFu };
};

namespace hwdetail {

template <typename HwT>
inline bool safe_wr(const HwT &hw, uint32_t seg, uint32_t off, uint32_t val) {
	if (!hw.wrSeg || rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(seg, off)) return false;
	return hw.wrSeg(hw.cookie, seg, off, val);
}

template <typename HwT>
inline bool safe_rmw(const HwT &hw, uint32_t seg, uint32_t off, uint32_t mask, uint32_t bits) {
	if (!hw.rdSeg || !hw.wrSeg || rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(seg, off)) return false;
	const uint32_t cur = hw.rdSeg(hw.cookie, seg, off);
	if (cur == 0xFFFFFFFFu) return false;
	return hw.wrSeg(hw.cookie, seg, off, (cur & ~mask) | (bits & mask));
}

} // namespace hwdetail

template <typename HwT>
inline void capture_pipe_y420_snapshot(const HwT &hw, uint32_t pipe, uint32_t otg, PipeY420Snapshot *snap) {
	if (!snap) return;
	*snap = PipeY420Snapshot {};
	if (!hw.rdSeg || pipe >= 4u || otg >= 4u) return;
	const uint32_t fb = pipe * kSeg2FmtStride;
	const uint32_t odmOff = otg * kSeg2OdmStride;
	const uint32_t otgOff = otg * kSeg2OtgStride;
	const uint32_t cscOff = pipe * kSeg3MpcOutCscStride;
	snap->mpcCoefFmt       = hw.rdSeg(hw.cookie, 3u, kSeg3MpcOutCscCoefFormat);
	snap->mpcCscMode       = hw.rdSeg(hw.cookie, 3u, kSeg3MpcOut0CscMode + cscOff);
	snap->fmtControl       = hw.rdSeg(hw.cookie, 2u, kSeg2Fmt0Control + fb);
	snap->fmtClampCntl     = hw.rdSeg(hw.cookie, 2u, kSeg2Fmt0ClampCntl + fb);
	snap->fmtMap420MemCtrl = hw.rdSeg(hw.cookie, 2u, kSeg2Fmt0Map420MemCtrl + fb);
	snap->fmt422Ctrl       = hw.rdSeg(hw.cookie, 2u, kSeg2Fmt0422Ctrl + fb);
	snap->optcDataFmt      = hw.rdSeg(hw.cookie, 2u, kSeg2Optc0DataFmt + odmOff);
	snap->otgHTimingCntl   = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + otgOff);
	snap->otgPixRateDiv    = hw.rdSeg(hw.cookie, 1u, kSeg1OtgPixRateDiv);
	snap->valid            = true;
}

// Program MPC_OUT{pipe} Output CSC for RGB -> Limited-Range YCbCr (BT.709 SDR or BT.2020 HDR10),
// using double-buffered RAMA/RAMB swap (matching Linux dcn20_mpc.c mpc2_set_output_csc),
// or disable Output CSC (bypass) when returning to RGB 4:4:4.
template <typename HwT>
inline bool program_mpc_output_csc(const HwT &hw, uint32_t pipe, bool enableY420, bool bt2020) {
	if (!hw.rdSeg || !hw.wrSeg || pipe >= 4u) return false;
	const uint32_t cscOff = pipe * kSeg3MpcOutCscStride;
	if (!enableY420) {
		return hwdetail::safe_rmw(hw, 3u, kSeg3MpcOut0CscMode + cscOff,
		                          kMpcOcscModeMask, kMpcOcscDisable);
	}

	// Ensure S2.13 fixed-point coefficient format (bit `pipe` = 0).
	const uint32_t coefFmtBit = (1u << pipe);
	if (!hwdetail::safe_rmw(hw, 3u, kSeg3MpcOutCscCoefFormat, coefFmtBit, 0u)) {
		return false;
	}

	const uint32_t curModeReg = hw.rdSeg(hw.cookie, 3u, kSeg3MpcOut0CscMode + cscOff);
	if (curModeReg == 0xFFFFFFFFu) return false;
	const uint32_t curActive = (curModeReg & kMpcOcscModeCurrentMask) >> kMpcOcscModeCurrentShift;
	const uint32_t nextMode = (curActive == kMpcOcscCoefA) ? kMpcOcscCoefB : kMpcOcscCoefA;
	const uint32_t ramBase = ((nextMode == kMpcOcscCoefA) ? kSeg3MpcOut0CscRamaBase : kSeg3MpcOut0CscRambBase) + cscOff;

	const uint16_t *mat = bt2020 ? kOcscBt2020Limited : kOcscBt709Limited;
	for (uint32_t i = 0u; i < 6u; ++i) {
		const uint32_t packed = static_cast<uint32_t>(mat[2u * i]) |
		                        (static_cast<uint32_t>(mat[2u * i + 1u]) << 16u);
		if (!hwdetail::safe_wr(hw, 3u, ramBase + i, packed)) {
			return false;
		}
	}
	return hwdetail::safe_rmw(hw, 3u, kSeg3MpcOut0CscMode + cscOff, kMpcOcscModeMask, nextMode);
}

// Program OPP Formatter registers for YCbCr 4:2:0 horizontal chroma subsampling & limited-range
// clamping (matching Linux dcn10_opp.c opp1_program_fmt + dcn20_opp.c), or restore RGB 4:4:4.
template <typename HwT>
inline bool program_opp_fmt_y420(const HwT &hw, uint32_t pipe, bool enableY420, uint8_t bpc,
                                 bool isPartnerPipe = false) {
	if (!hw.rdSeg || !hw.wrSeg || pipe >= 4u) return false;
	const uint32_t fb = pipe * kSeg2FmtStride;
	bool ok = true;
	if (enableY420) {
		ok &= hwdetail::safe_rmw(hw, 2u, kSeg2Fmt0Map420MemCtrl + fb, kFmtMap420PwrForceMask, 0u);
		const uint32_t clampBits = kFmtClampDataEnBit |
		                           ((fmt_clamp_color_format_for_bpc(bpc) << kFmtClampColorFmtShift) &
		                            kFmtClampColorFmtMask);
		ok &= hwdetail::safe_rmw(hw, 2u, kSeg2Fmt0ClampCntl + fb, kFmtClampClearMask, clampBits);
		ok &= hwdetail::safe_rmw(hw, 2u, kSeg2Fmt0Control + fb,
		                         kFmtControlY420ClearMask, kFmtControlY420SetBits);
		ok &= hwdetail::safe_rmw(hw, 2u, kSeg2Fmt0422Ctrl + fb,
		                         kFmt422LeftEdgeExtraMask, isPartnerPipe ? 1u : 0u);
	} else {
		ok &= hwdetail::safe_rmw(hw, 2u, kSeg2Fmt0Control + fb, kFmtControlY420ClearMask, 0u);
		ok &= hwdetail::safe_rmw(hw, 2u, kSeg2Fmt0ClampCntl + fb, kFmtClampClearMask, 0u);
		ok &= hwdetail::safe_rmw(hw, 2u, kSeg2Fmt0422Ctrl + fb, kFmt422LeftEdgeExtraMask, 0u);
	}
	return ok;
}

// Program OPTC_DATA_FORMAT_CONTROL (OPTC_DATA_FORMAT = 2 for Y420, 0 for RGB444; preserving
// OPTC_DSC_MODE [5:4]) and OTG_H_TIMING_CNTL (OTG_H_TIMING_DIV_MODE = 1 for Y420 or 2:1 ODM).
template <typename HwT>
inline bool program_optc_y420(const HwT &hw, uint32_t otg, bool enableY420, bool keepOdmDiv2 = false) {
	if (!hw.rdSeg || !hw.wrSeg || otg >= 4u) return false;
	const uint32_t odmOff = otg * kSeg2OdmStride;
	const uint32_t otgOff = otg * kSeg2OtgStride;
	const uint32_t dataFmt = enableY420 ? 2u : 0u;
	const uint32_t hDiv = (enableY420 || keepOdmDiv2) ? 1u : 0u;
	bool ok = true;
	ok &= hwdetail::safe_rmw(hw, 2u, kSeg2Optc0DataFmt + odmOff, kOptcDataFmtMask, dataFmt);
	ok &= hwdetail::safe_rmw(hw, 2u, kSeg2Otg0HTimingCntl + otgOff, kOtgHTimingDivModeMask, hDiv);
	return ok;
}

// Program DCCG OTG_PIXEL_RATE_DIV.OTG{otg}_TMDS_PIXEL_RATE_DIV (matching Linux dcn401_dccg.c):
//   - YCbCr 4:2:0 TMDS: 0 (PIXEL_RATE_DIV_BY_2)
//   - RGB 4:4:4 TMDS:   1 (PIXEL_RATE_DIV_BY_4)
// Applies the DENTIST_DISPCLK_CNTL write-back + CHG_DONE poll workaround whenever the divider bit
// changes and live DENTIST_DISPCLK_CNTL is non-zero.
template <typename HwT>
inline bool program_dccg_tmds_pixel_rate_div(const HwT &hw, uint32_t otg, bool enableY420) {
	if (!hw.rdSeg || !hw.wrSeg || otg >= 4u) return false;
	const uint32_t bit = otg_tmds_div_bit(otg);
	const uint32_t cur = hw.rdSeg(hw.cookie, 1u, kSeg1OtgPixRateDiv);
	if (cur == 0xFFFFFFFFu) return false;
	const uint32_t wantBits = enableY420 ? 0u : bit;
	if ((cur & bit) == wantBits) return true;
	if (!hwdetail::safe_wr(hw, 1u, kSeg1OtgPixRateDiv, (cur & ~bit) | wantBits)) {
		return false;
	}
	const uint32_t dentist = hw.rdSeg(hw.cookie, 1u, kSeg1DentistDispclkCntl);
	if (dentist != 0u && dentist != 0xFFFFFFFFu) {
		(void)hwdetail::safe_wr(hw, 1u, kSeg1DentistDispclkCntl, dentist);
		for (uint32_t iter = 0u; iter < 40u; ++iter) {
			const uint32_t st = hw.rdSeg(hw.cookie, 1u, kSeg1DentistDispclkCntl);
			if (st == 0xFFFFFFFFu || (st & kDentistDispclkChgDoneBit) != 0u) break;
			if (hw.delayUs) hw.delayUs(hw.cookie, 50u);
		}
	}
	return true;
}

template <typename HwT>
inline void restore_pipe_y420_snapshot(const HwT &hw, uint32_t pipe, uint32_t otg,
                                       const PipeY420Snapshot &snap) {
	if (!snap.valid || !hw.wrSeg || pipe >= 4u || otg >= 4u) return;
	const uint32_t fb = pipe * kSeg2FmtStride;
	const uint32_t odmOff = otg * kSeg2OdmStride;
	const uint32_t otgOff = otg * kSeg2OtgStride;
	const uint32_t cscOff = pipe * kSeg3MpcOutCscStride;
	if (snap.mpcCscMode != 0xFFFFFFFFu) {
		(void)hwdetail::safe_wr(hw, 3u, kSeg3MpcOut0CscMode + cscOff, snap.mpcCscMode);
	}
	if (snap.mpcCoefFmt != 0xFFFFFFFFu) {
		(void)hwdetail::safe_rmw(hw, 3u, kSeg3MpcOutCscCoefFormat, 1u << pipe, snap.mpcCoefFmt);
	}
	if (snap.fmtControl != 0xFFFFFFFFu) {
		(void)hwdetail::safe_wr(hw, 2u, kSeg2Fmt0Control + fb, snap.fmtControl);
	}
	if (snap.fmtClampCntl != 0xFFFFFFFFu) {
		(void)hwdetail::safe_wr(hw, 2u, kSeg2Fmt0ClampCntl + fb, snap.fmtClampCntl);
	}
	if (snap.fmtMap420MemCtrl != 0xFFFFFFFFu) {
		(void)hwdetail::safe_wr(hw, 2u, kSeg2Fmt0Map420MemCtrl + fb, snap.fmtMap420MemCtrl);
	}
	if (snap.fmt422Ctrl != 0xFFFFFFFFu) {
		(void)hwdetail::safe_wr(hw, 2u, kSeg2Fmt0422Ctrl + fb, snap.fmt422Ctrl);
	}
	if (snap.optcDataFmt != 0xFFFFFFFFu) {
		(void)hwdetail::safe_rmw(hw, 2u, kSeg2Optc0DataFmt + odmOff, kOptcDataFmtMask, snap.optcDataFmt);
	}
	if (snap.otgHTimingCntl != 0xFFFFFFFFu) {
		(void)hwdetail::safe_rmw(hw, 2u, kSeg2Otg0HTimingCntl + otgOff,
		                         kOtgHTimingCntlRestoreMask, snap.otgHTimingCntl);
	}
	if (snap.otgPixRateDiv != 0xFFFFFFFFu) {
		const uint32_t divBit = otg_tmds_div_bit(otg);
		(void)hwdetail::safe_rmw(hw, 1u, kSeg1OtgPixRateDiv, divBit, snap.otgPixRateDiv);
	}
}

} // namespace rdna4hdmi420
