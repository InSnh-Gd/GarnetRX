// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn41_hdmi_frl_pure.h: DCN 4.01 HPO HDMI 2.1 FRL (up to FRL6 48 Gbps) +
// DSC 1.2a pure-integer capability decoder, slice/BPP/Tri-Byte planner,
// HDMI 2.1a CVTEM Extended Metadata Packet (EMP) packer, DMUB FRL PHY command
// builder, and HPO FRL + DSC hardware orchestration helpers.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "dcn41_dpms_pure.h"
#include "dcn41_hdmi_auto_pure.h"
#include "dcn41_hdmi_frl.h"
#include "dcn41_modeset.h"
#include "edid_modes_pure.h"

namespace rdna4hdmifrl {

// ---- HDMI 2.1a DSC 1.2a constants ----
constexpr uint32_t kCvtemPacketCount       = 6u;   // 6 consecutive EMPs (seq 0..5)
constexpr uint32_t kCvtemPacketBytes       = 36u;  // 4-byte VPG header + 32-byte payload
constexpr uint32_t kCvtemVpg4BaseSlot      = 4u;   // VPG4 slots 4..9 (slots 0=AVI, 3=HDR SMD)
constexpr uint32_t kCvtemDataSetLength     = 136u; // 128 B PPS + 8 B CVTEM sync metadata
constexpr uint32_t kHdmiDscMaxSliceWidth   = 2720u; // HDMI 2.1a Table 10-7 max slice width
constexpr uint32_t kDcn41SingleDsccMaxSl   = 4u;   // DCN 4.01 DSCC max slices/engine
constexpr uint32_t kDcn41DualDsccMaxSl     = 8u;   // 2:1 ODM dual-DSCC max slices
constexpr uint32_t kHdmiDscDefaultLbBits   = 13u;  // VESA DSC 1.2a / DCN 4.01 line buffer depth
constexpr uint16_t kHdmiDscForceAutoBpp    = 0xFFFFu; // Diagnostic sentinel: force DSC using quality ladder
constexpr uint8_t  kCvtemDataSetTagLsb     = 0x02u;   // HDMI 2.1a Table 10-12 CVTEM Data_Set_Tag = 0x0002

// Decoded HDMI 2.1a HF-VSDB / HF-SCDB DSC 1.2a sink capabilities (Table 10-7).
struct HdmiDscSinkCaps {
	bool     supported { false };
	uint8_t  maxSlices { 0u };         // 1, 2, 4, 8, 12, 16
	uint32_t maxSliceClkKhz { 0u };    // 340000 or 400000 kHz per slice
	uint32_t maxPixelClkKhz { 0u };    // maxSlices * maxSliceClkKhz
	uint8_t  maxFrlRateCode { 0u };    // Effective max FRL rate for DSC (1..6)
	uint32_t maxTotalChunkBytes { 0u }; // (DSC_TotalChunkKBytes + 1) * 1024
	bool     supports8bpc { false };
	bool     supports10bpc { false };
	bool     supports12bpc { false };
	bool     supports16bpc { false };
	bool     native420 { false };
	bool     allBpp { false };
};

// Decode HDMI 2.1a Table 10-7 DSC 1.2a capabilities from parsed HF-VSDB / HF-SCDB.
// Fails closed (supported = false) whenever mandatory DSC fields are missing or invalid.
inline HdmiDscSinkCaps decode_hdmi_dsc_caps(const rdna4hdmiauto::HdmiSinkCaps &caps) {
	HdmiDscSinkCaps out {};
	if (!caps.valid || !caps.isHdmi || !caps.dsc12Supported) return out;
	if (!caps.dscTotalChunkKBytesValid) return out;

	uint8_t maxSl = 0u;
	uint32_t perSliceKhz = 0u;
	switch (caps.dscMaxSlicesCode) {
		case 1u: maxSl = 1u;  perSliceKhz = 340000u; break;
		case 2u: maxSl = 2u;  perSliceKhz = 340000u; break;
		case 3u: maxSl = 4u;  perSliceKhz = 340000u; break;
		case 4u: maxSl = 8u;  perSliceKhz = 340000u; break;
		case 5u: maxSl = 8u;  perSliceKhz = 400000u; break;
		case 6u: maxSl = 12u; perSliceKhz = 400000u; break;
		case 7u: maxSl = 16u; perSliceKhz = 400000u; break;
		default: return out;
	}

	uint8_t effFrl = caps.dscMaxFrlRateCode;
	if (effFrl == 0u || effFrl > 6u) return out;
	if (caps.maxFrlRateCode > 0u && caps.maxFrlRateCode < effFrl) {
		effFrl = caps.maxFrlRateCode;
	}

	out.supported = true;
	out.maxSlices = maxSl;
	out.maxSliceClkKhz = perSliceKhz;
	out.maxPixelClkKhz = static_cast<uint32_t>(maxSl) * perSliceKhz;
	out.maxFrlRateCode = effFrl;
	out.maxTotalChunkBytes = (static_cast<uint32_t>(caps.dscTotalChunkKBytes) + 1u) * 1024u;
	out.supports8bpc = true;
	out.supports10bpc = caps.dsc10bpc;
	out.supports12bpc = caps.dsc12bpc;
	out.supports16bpc = caps.dsc16bpc;
	out.native420 = caps.dscNative420;
	out.allBpp = caps.dscAllBpp;
	return out;
}

inline bool hdmi_dsc_supports_bpc(const HdmiDscSinkCaps &dsc, uint8_t bpc) {
	if (!dsc.supported) return false;
	if (bpc == 8u) return dsc.supports8bpc;
	if (bpc == 10u) return dsc.supports10bpc;
	if (bpc == 12u) return dsc.supports12bpc;
	return false;
}

// Result of pure-integer HDMI 2.1 FRL + optional DSC 1.2a planning.
struct HdmiFrlDscPlan {
	bool                     ok { false };
	uint8_t                  frlRateCode { 0u };     // 1..6 (lowest viable FRL rate)
	uint8_t                  maxSinkFrlCode { 0u };  // Ceiling for link training start
	bool                     useDsc { false };
	bool                     dualDsc { false };      // True when slicesH > 4 (2:1 ODM dual-DSCC)
	uint8_t                  bpc { 8u };
	uint8_t                  dscSlicesH { 0u };
	uint32_t                 dscSliceHeight { 0u };
	uint16_t                 dscBppX16 { 0u };
	rdna4modeset::DscParams  dscParams {};
	struct dcn41_frl_tb_params tb {};
};

// Choose the smallest valid horizontal slice count in {1, 2, 4, 8} that satisfies
// sink slice cap, per-slice pixel clock, slice width <= 2720, and DCN 4.01 DSCC limits.
inline uint8_t choose_hdmi_dsc_slices_h(uint32_t width, uint32_t pixelClockKhz,
                                        const HdmiDscSinkCaps &dsc,
                                        bool allowDualDsc = false,
                                        uint8_t minSlices = 1u) {
	if (!dsc.supported || width == 0u || pixelClockKhz == 0u) return 0u;
	if (pixelClockKhz > dsc.maxPixelClkKhz) return 0u;

	const uint8_t hwMax = allowDualDsc ? static_cast<uint8_t>(kDcn41DualDsccMaxSl)
	                                   : static_cast<uint8_t>(kDcn41SingleDsccMaxSl);
	const uint8_t cap = (dsc.maxSlices < hwMax) ? dsc.maxSlices : hwMax;
	static constexpr uint8_t kCandidates[] = { 1u, 2u, 4u, 8u };
	for (uint8_t s : kCandidates) {
		if (s < minSlices) continue;
		if (s > cap) break;
		if ((width % s) != 0u) continue;
		const uint32_t sliceW = width / s;
		if (sliceW == 0u || sliceW > kHdmiDscMaxSliceWidth) continue;
		const uint32_t perSliceClk = (pixelClockKhz + s - 1u) / s;
		if (perSliceClk > dsc.maxSliceClkKhz) continue;
		return s;
	}
	return 0u;
}

// Plan HDMI 2.1 FRL link rate, Tri-Byte parameters, and (when needed or requested)
// VESA DSC 1.2a slice/BPP/PPS parameters for an arbitrary timing & sink.
// Policy:
//   1. If forcedBppX16 == 0, first search uncompressed FRL1..sinkMaxFrl via exact
//      Tri-Byte / borrow-mode validation (picking lowest viable FRL rate).
//   2. If uncompressed does not fit (or forcedBppX16 != 0) and sink advertises valid
//      HDMI 2.1a DSC 1.2a caps for `bpc`, evaluate BPP candidates in descending quality
//      order ({15, 12, 10, 8} bpp, or forcedBppX16) and select the lowest FRL rate
//      passing chunk-size, VESA DSC 1.2a PPS, and Tri-Byte/borrow checks.
//   3. Fails closed (ok = false) if neither uncompressed FRL nor DSC fits within caps.
inline HdmiFrlDscPlan plan_hdmi_frl_and_dsc(const rdna4edidmodes::DetailedTiming &timing,
                                            const rdna4hdmiauto::HdmiSinkCaps &caps,
                                            uint8_t bpc,
                                            bool allowDsc = true,
                                            bool allowDualDsc = false,
                                            uint16_t forcedBppX16 = 0u,
                                            uint32_t audioSampleHz = 48000u,
                                            uint8_t audioChannels = 2u,
                                            uint32_t singlePipeMaxClkKhz = 0u) {
	HdmiFrlDscPlan out {};
	if (!caps.valid || !caps.isHdmi || caps.maxFrlRateCode == 0u ||
	    (bpc != 8u && bpc != 10u && bpc != 12u) ||
	    timing.interlaced || timing.width == 0u || timing.height == 0u ||
	    timing.hBlank == 0u || timing.vBlank == 0u || timing.pixelClockHz == 0u) {
		return out;
	}

	const uint8_t sinkMaxFrl = (caps.maxFrlRateCode <= 6u) ? caps.maxFrlRateCode : 6u;
	const uint32_t pclkKhz = static_cast<uint32_t>((timing.pixelClockHz + 500ULL) / 1000ULL);
	out.bpc = bpc;
	out.maxSinkFrlCode = sinkMaxFrl;

	// 1. Try uncompressed FRL1..sinkMaxFrl when caller did not force DSC.
	if (forcedBppX16 == 0u) {
		for (uint8_t code = 1u; code <= sinkMaxFrl; ++code) {
			struct dcn41_frl_tb_input tbin {};
			tbin.frl_rate_code = code;
			tbin.pixel_clock_khz = pclkKhz;
			tbin.h_active = timing.width;
			tbin.h_blank = timing.hBlank;
			tbin.bpc = bpc;
			tbin.pixel_encoding = DCN41_FRL_ENC_RGB444;
			tbin.compressed = 0u;
			tbin.audio_sample_hz = audioSampleHz;
			tbin.audio_channels = audioChannels;

			struct dcn41_frl_tb_params tb {};
			if (dcn41_hdmi_frl_calc_tb_params(&tbin, &tb) == DCN41_FRL_OK) {
				out.ok = true;
				out.frlRateCode = code;
				out.useDsc = false;
				out.tb = tb;
				return out;
			}
		}
	}

	if (!allowDsc) return out;

	// 2. Evaluate HDMI 2.1a DSC 1.2a across supported slice counts and BPP quality ladder.
	const HdmiDscSinkCaps dsc = decode_hdmi_dsc_caps(caps);
	if (!hdmi_dsc_supports_bpc(dsc, bpc)) return out;

	const bool needOdmForClk = allowDualDsc && singlePipeMaxClkKhz > 0u && pclkKhz > singlePipeMaxClkKhz;
	const uint8_t slicesH = choose_hdmi_dsc_slices_h(
	    timing.width, pclkKhz, dsc, allowDualDsc, needOdmForClk ? 2u : 1u);
	if (slicesH == 0u) return out;
	if (needOdmForClk && (slicesH < 2u || (slicesH & 1u) != 0u)) return out;

	const uint32_t sliceH = rdna4modeset::chooseDscSliceHeight(timing.height);
	if (sliceH == 0u || (timing.height % sliceH) != 0u) return out;
	const uint32_t sliceW = timing.width / slicesH;

	uint16_t bppCandidates[4] { 15u * 16u, 12u * 16u, 10u * 16u, 8u * 16u };
	size_t bppCount = 4u;
	if (forcedBppX16 != 0u && forcedBppX16 != kHdmiDscForceAutoBpp) {
		bppCandidates[0] = forcedBppX16;
		bppCount = 1u;
	}

	const uint32_t lbDepth = (kHdmiDscDefaultLbBits <= rdna4modeset::kDcn41MaxLineBufDepth)
	                             ? kHdmiDscDefaultLbBits
	                             : rdna4modeset::kDcn41MaxLineBufDepth;

	for (size_t bi = 0u; bi < bppCount; ++bi) {
		const uint16_t bppX16 = bppCandidates[bi];
		// Skip compression ratios >= uncompressed pixel bits.
		if (bppX16 >= static_cast<uint16_t>(bpc) * 3u * 16u) continue;
		if (rdna4modeset::dscBppTableIndex(bppX16) < 0) continue;

		// Enforce HDMI 2.1a DSC_TotalChunkKBytes cap across all horizontal slices.
		const uint32_t chunkBytes = static_cast<uint32_t>(
		    (static_cast<uint64_t>(bppX16) * static_cast<uint64_t>(sliceW) + 127ULL) / 128ULL);
		if (static_cast<uint64_t>(slicesH) * static_cast<uint64_t>(chunkBytes) >
		    static_cast<uint64_t>(dsc.maxTotalChunkBytes)) {
			continue;
		}

		rdna4modeset::DscParams ppsParams {};
		if (!rdna4modeset::computeDscParams(timing.width, timing.height, slicesH, sliceH, lbDepth,
		                                    &ppsParams, /*blockPredEnable=*/true,
		                                    /*dscVersionMinor=*/2u, bpc, bppX16)) {
			continue;
		}

		for (uint8_t code = 1u; code <= dsc.maxFrlRateCode; ++code) {
			struct dcn41_frl_tb_input tbin {};
			tbin.frl_rate_code = code;
			tbin.pixel_clock_khz = pclkKhz;
			tbin.h_active = timing.width;
			tbin.h_blank = timing.hBlank;
			tbin.bpc = bpc;
			tbin.pixel_encoding = DCN41_FRL_ENC_RGB444;
			tbin.compressed = 1u;
			tbin.dsc_slices_h = slicesH;
			tbin.dsc_slice_width = sliceW;
			tbin.dsc_bpp_x16 = bppX16;
			tbin.audio_sample_hz = audioSampleHz;
			tbin.audio_channels = audioChannels;

			struct dcn41_frl_tb_params tb {};
			if (dcn41_hdmi_frl_calc_tb_params(&tbin, &tb) == DCN41_FRL_OK) {
				out.ok = true;
				out.frlRateCode = code;
				out.maxSinkFrlCode = dsc.maxFrlRateCode;
				out.useDsc = true;
				out.dualDsc = (slicesH > kDcn41SingleDsccMaxSl) || needOdmForClk;
				out.dscSlicesH = slicesH;
				out.dscSliceHeight = sliceH;
				out.dscBppX16 = bppX16;
				out.dscParams = ppsParams;
				out.tb = tb;
				return out;
			}
		}
	}

	return out;
}

// ---- HDMI 2.1a CVTEM Extended Metadata Packet (EMP) Packer ----
// Packs 128-byte VESA DSC 1.2a PPS + 8-byte HDMI 2.1a Table 10-12 horizontal sync
// metadata (HFront, HSync, HBack, HCActiveBytes) into 6 consecutive 36-byte VPG4 packets.
inline void pack_hdmi_dsc_cvtem_emp(const uint8_t pps[128],
                                    uint16_t hFront, uint16_t hSync,
                                    uint16_t hBack, uint16_t hcActiveBytes,
                                    uint8_t pkts[kCvtemPacketCount][kCvtemPacketBytes],
                                    bool isNew = true) {
	uint8_t dataset[kCvtemDataSetLength] {};
	memcpy(dataset, pps, 128u);
	// HDMI 2.1a Table 10-12: MD128..MD135 are 16-bit little-endian HFront/HSync/HBack/HCActiveBytes.
	dataset[128] = static_cast<uint8_t>(hFront & 0xFFu);
	dataset[129] = static_cast<uint8_t>((hFront >> 8) & 0xFFu);
	dataset[130] = static_cast<uint8_t>(hSync & 0xFFu);
	dataset[131] = static_cast<uint8_t>((hSync >> 8) & 0xFFu);
	dataset[132] = static_cast<uint8_t>(hBack & 0xFFu);
	dataset[133] = static_cast<uint8_t>((hBack >> 8) & 0xFFu);
	dataset[134] = static_cast<uint8_t>(hcActiveBytes & 0xFFu);
	dataset[135] = static_cast<uint8_t>((hcActiveBytes >> 8) & 0xFFu);

	size_t srcOff = 0u;
	for (uint32_t i = 0u; i < kCvtemPacketCount; ++i) {
		uint8_t *p = pkts[i];
		memset(p, 0, kCvtemPacketBytes);
		p[0] = 0x7Fu; // HB0: Extended Metadata Packet
		p[1] = static_cast<uint8_t>((i == 0u ? 0x80u : 0x00u) |
		                            (i == (kCvtemPacketCount - 1u) ? 0x40u : 0x00u));
		p[2] = static_cast<uint8_t>(i); // HB2: Sequence_Index (0..5)
		p[3] = 0x00u;                   // HB3: reserved VPG word padding

		uint8_t *pb = p + 4u;
		size_t dstOff = 0u;
		if (i == 0u) {
			// PB0: New(bit7), End=0, DS_Type=0, AFR=0, VFR=1(bit2), Sync=1(bit1)
			pb[0] = isNew ? 0x86u : 0x06u;
			pb[1] = 0x00u;                 // Reserved
			pb[2] = 0x01u;                 // Organization_ID = 1 (HDMI Forum)
			pb[3] = 0x00u;                 // Data_Set_Tag MSB
			pb[4] = kCvtemDataSetTagLsb;   // Data_Set_Tag LSB = 0x0002 (CVTEM)
			pb[5] = static_cast<uint8_t>((kCvtemDataSetLength >> 8) & 0xFFu);
			pb[6] = static_cast<uint8_t>(kCvtemDataSetLength & 0xFFu);
			dstOff = 7u;
		}
		const size_t avail = 28u - dstOff;
		const size_t rem = (srcOff < kCvtemDataSetLength) ? (kCvtemDataSetLength - srcOff) : 0u;
		const size_t copyN = (rem < avail) ? rem : avail;
		if (copyN > 0u) {
			memcpy(pb + dstOff, dataset + srcOff, copyN);
			srcOff += copyN;
		}
	}
}

// Verify CVTEM EMP framing and extract the 128-byte PPS back out for lossless round-trip validation.
inline bool unpack_and_verify_cvtem_emp(const uint8_t pkts[kCvtemPacketCount][kCvtemPacketBytes],
                                        uint8_t ppsOut[128],
                                        uint16_t *hcActiveBytesOut = nullptr) {
	uint8_t dataset[kCvtemDataSetLength] {};
	size_t dstOff = 0u;
	for (uint32_t i = 0u; i < kCvtemPacketCount; ++i) {
		const uint8_t *p = pkts[i];
		if (p[0] != 0x7Fu || p[2] != static_cast<uint8_t>(i)) return false;
		const uint8_t wantHb1 = static_cast<uint8_t>((i == 0u ? 0x80u : 0x00u) |
		                                             (i == (kCvtemPacketCount - 1u) ? 0x40u : 0x00u));
		if (p[1] != wantHb1) return false;
		const uint8_t *pb = p + 4u;
		size_t srcOff = 0u;
		if (i == 0u) {
			if (pb[2] != 0x01u || pb[3] != 0x00u || pb[4] != kCvtemDataSetTagLsb) return false;
			const uint16_t dsLen = static_cast<uint16_t>((static_cast<uint16_t>(pb[5]) << 8) | pb[6]);
			if (dsLen != kCvtemDataSetLength) return false;
			srcOff = 7u;
		}
		const size_t avail = 28u - srcOff;
		const size_t rem = kCvtemDataSetLength - dstOff;
		const size_t copyN = (rem < avail) ? rem : avail;
		if (copyN > 0u) {
			memcpy(dataset + dstOff, pb + srcOff, copyN);
			dstOff += copyN;
		}
	}
	if (dstOff != kCvtemDataSetLength) return false;
	if (ppsOut) memcpy(ppsOut, dataset, 128u);
	if (hcActiveBytesOut) {
		*hcActiveBytesOut = static_cast<uint16_t>(
		    static_cast<uint16_t>(dataset[134]) | (static_cast<uint16_t>(dataset[135]) << 8));
	}
	return true;
}

inline uint16_t compute_cvtem_hc_active_bytes(const rdna4modeset::DscParams &dscParams,
                                              const struct dcn41_frl_tb_params &tb) {
	const uint32_t exactBytes = dscParams.numSlicesH * dscParams.sliceChunkSize;
	if (exactBytes > 0u) {
		return static_cast<uint16_t>(exactBytes & 0xFFFFu);
	}
	return static_cast<uint16_t>((tb.hc_active_target * 3u) & 0xFFFFu);
}

// Upload all 6 CVTEM EMP packets to HPO HDMI VPG4 slots 4..9 with EMP bit set (New=1).
inline bool upload_hdmi_hpo_dsc_emp(const struct dcn41_hdmi_frl_io *io,
                                    const rdna4modeset::DscParams &dscParams,
                                    const rdna4edidmodes::DetailedTiming &timing,
                                    const struct dcn41_frl_tb_params &tb) {
	if (!io) return false;
	uint8_t pps[128] {};
	rdna4modeset::packDscPps128(dscParams, pps);
	const uint16_t hFront = static_cast<uint16_t>(timing.hSyncOffset & 0xFFFFu);
	const uint16_t hSync = static_cast<uint16_t>(timing.hSyncWidth & 0xFFFFu);
	const uint16_t hBack = (timing.hBlank >= timing.hSyncOffset + timing.hSyncWidth)
	                           ? static_cast<uint16_t>((timing.hBlank - timing.hSyncOffset - timing.hSyncWidth) & 0xFFFFu)
	                           : 0u;
	const uint16_t hcActiveBytes = compute_cvtem_hc_active_bytes(dscParams, tb);

	uint8_t pkts[kCvtemPacketCount][kCvtemPacketBytes] {};
	pack_hdmi_dsc_cvtem_emp(pps, hFront, hSync, hBack, hcActiveBytes, pkts, /*isNew=*/true);
	for (uint32_t i = 0u; i < kCvtemPacketCount; ++i) {
		if (dcn41_hpo_hdmi_upload_vpg4_packet(io, kCvtemVpg4BaseSlot + i, pkts[i],
		                                      /*line_num=*/2u, /*is_emp=*/false,
		                                      /*continuous=*/true) != DCN41_FRL_OK) {
			return false;
		}
	}
	return true;
}

// Clear PB0 bit 7 (New=0) on CVTEM Packet 0 (VPG4 slot 4) via frame-synchronized update
// after initial stream startup so steady-state frames transmit New=0 per HDMI 2.1a Table 10-12.
inline bool clear_hdmi_hpo_dsc_emp_new_bit(const struct dcn41_hdmi_frl_io *io,
                                           const rdna4modeset::DscParams &dscParams,
                                           const rdna4edidmodes::DetailedTiming &timing,
                                           const struct dcn41_frl_tb_params &tb) {
	if (!io) return false;
	uint8_t pps[128] {};
	rdna4modeset::packDscPps128(dscParams, pps);
	const uint16_t hFront = static_cast<uint16_t>(timing.hSyncOffset & 0xFFFFu);
	const uint16_t hSync = static_cast<uint16_t>(timing.hSyncWidth & 0xFFFFu);
	const uint16_t hBack = (timing.hBlank >= timing.hSyncOffset + timing.hSyncWidth)
	                           ? static_cast<uint16_t>((timing.hBlank - timing.hSyncOffset - timing.hSyncWidth) & 0xFFFFu)
	                           : 0u;
	const uint16_t hcActiveBytes = compute_cvtem_hc_active_bytes(dscParams, tb);

	uint8_t pkts[kCvtemPacketCount][kCvtemPacketBytes] {};
	pack_hdmi_dsc_cvtem_emp(pps, hFront, hSync, hBack, hcActiveBytes, pkts, /*isNew=*/false);
	return dcn41_hpo_hdmi_upload_vpg4_packet_ex(io, kCvtemVpg4BaseSlot, pkts[0],
	                                            /*line_num=*/2u, /*is_emp=*/false,
	                                            /*continuous=*/true, /*frame_update=*/true) == DCN41_FRL_OK;
}

inline void disable_hdmi_hpo_dsc_emp(const struct dcn41_hdmi_frl_io *io) {
	if (!io) return;
	for (uint32_t i = 0u; i < kCvtemPacketCount; ++i) {
		(void)dcn41_hpo_hdmi_disable_vpg4_slot(io, kCvtemVpg4BaseSlot + i);
	}
}

// ---- DMUB DIG1_TRANSMITTER_CONTROL Builder for HDMI 2.1 FRL ----
// action: 0 = disable FRL PHY, 1 = enable FRL PHY at rateCode/ffeLevel, 2 = update TX FFE drive.
inline bool build_dmub_hdmi_frl_phy_cmd(rdna4dpms::DmubCmd *cmd,
                                        uint8_t phyId, uint8_t hpdInst,
                                        uint32_t action, uint8_t rateCode,
                                        uint8_t ffeLevel) {
	if (!cmd || phyId >= 4u || hpdInst >= 4u) return false;
	const uint8_t hpdSel = static_cast<uint8_t>(hpdInst + 1u);

	if (action == 0u) {
		rdna4dpms::build_dmub_transmitter_control(
		    cmd, phyId, rdna4dpms::kAtomXmitDisable,
		    static_cast<uint8_t>(rdna4dpms::kDigModeHdmiFrl),
		    /*laneCount=*/4u, /*pixelClockKhz=*/0u, hpdSel,
		    /*digFeSel=*/0u, rdna4dpms::kConnObjIdHdmiA, /*hpoInstance=*/0u);
		return true;
	}

	struct dcn41_frl_rate_info rate {};
	if (!dcn41_hdmi_frl_rate_info(rateCode, &rate)) return false;

	if (action == 1u) {
		rdna4dpms::build_dmub_transmitter_control(
		    cmd, phyId, rdna4dpms::kAtomXmitEnable,
		    static_cast<uint8_t>(rdna4dpms::kDigModeHdmiFrl),
		    rate.lanes, rate.char_clk_khz, hpdSel,
		    /*digFeSel=*/0u, rdna4dpms::kConnObjIdHdmiA, /*hpoInstance=*/0u);
		return true;
	}
	if (action == 2u) {
		rdna4dpms::build_dmub_transmitter_control(
		    cmd, phyId, rdna4dpms::kAtomXmitSetDrive,
		    static_cast<uint8_t>(ffeLevel & 0x03u),
		    rate.lanes, rate.char_clk_khz, hpdSel,
		    /*digFeSel=*/0u, rdna4dpms::kConnObjIdHdmiA, /*hpoInstance=*/0u,
		    /*txffeLaneSel=*/0u);
		return true;
	}
	return false;
}

// Configure DCN 4.01 DSCC engine(s) + OPTC DSC bits for HDMI 2.1 FRL + DSC 1.2a,
// reusing rdna4modeset::configureSingleDscEngine and configureOptcDsc directly.
inline bool configure_hdmi_hpo_dsc(const rdna4modeset::Hw &msHw,
                                   uint32_t priPipe, uint32_t otg,
                                   bool enable, const rdna4modeset::DscParams *dscParams,
                                   bool dualDsc = false, uint32_t partnerPipe = 0xFFFFFFFFu) {
	if (!msHw.rdSeg || !msHw.wrSeg || priPipe >= 4u || otg >= 4u) return false;
	if (!enable) {
		rdna4modeset::configureOptcDsc(msHw, otg, false, nullptr, /*isHdmiFrl=*/true);
		bool ok = rdna4modeset::configureSingleDscEngine(msHw, priPipe, priPipe, false, nullptr, 0u);
		if (dualDsc && partnerPipe < 4u && partnerPipe != priPipe) {
			ok &= rdna4modeset::configureSingleDscEngine(msHw, partnerPipe, partnerPipe, false, nullptr, 0u);
		}
		return ok;
	}
	if (!dscParams || dscParams->numSlicesH == 0u) return false;
	if (dualDsc) {
		if (partnerPipe >= 4u || partnerPipe == priPipe ||
		    (dscParams->numSlicesH % 2u) != 0u || (dscParams->picWidth % 2u) != 0u) {
			return false;
		}
		const uint32_t perEng = dscParams->numSlicesH / 2u;
		const uint32_t perEngWidth = dscParams->picWidth / 2u;
		if (!rdna4modeset::configureSingleDscEngine(msHw, priPipe, priPipe, true, dscParams, perEng, perEngWidth)) {
			return false;
		}
		if (!rdna4modeset::configureSingleDscEngine(msHw, partnerPipe, partnerPipe, true, dscParams, perEng, perEngWidth)) {
			(void)rdna4modeset::configureSingleDscEngine(msHw, priPipe, priPipe, false, nullptr, 0u);
			return false;
		}
	} else {
		if (!rdna4modeset::configureSingleDscEngine(msHw, priPipe, priPipe, true, dscParams,
		                                            dscParams->numSlicesH, dscParams->picWidth)) {
			return false;
		}
	}
	rdna4modeset::configureOptcDsc(msHw, otg, true, dscParams, /*isHdmiFrl=*/true);
	return true;
}

// ---- Turning off a secondary head that runs FRL ----

enum class SecondaryFrlOff : uint8_t {
	Off,         // link, clocks and PHY are off
	NotAttached, // the PHY is not on the HPO encoder; no register was written
	PhyNoAnswer, // everything is detached, but the firmware did not confirm the PHY off
	LeftLit,     // the PHY could not be detached, so it was left powered
	Lost,        // a register read all-ones; nothing was accessed after it
	Refused,     // bad route or missing callbacks; no access
};

inline const char *secondary_frl_off_name(SecondaryFrlOff r) {
	switch (r) {
	case SecondaryFrlOff::Off:         return "off";
	case SecondaryFrlOff::NotAttached: return "not attached";
	case SecondaryFrlOff::PhyNoAnswer: return "PHY off not confirmed";
	case SecondaryFrlOff::LeftLit:     return "PHY left powered";
	case SecondaryFrlOff::Lost:        return "registers unavailable";
	case SecondaryFrlOff::Refused:     return "refused";
	}
	return "?";
}

// Order matters: powering the PHY off while HDMICHARCLK0, PHYSYMCLK or PHY_MUX still use it
// leaves the display block on a stopped clock. The PHY-off command is therefore sent only
// after all three have been read back as detached.
inline SecondaryFrlOff disable_secondary_frl_link_hw(const rdna4modeset::Hw &source,
                                                     const rdna4hdmiauto::SecondaryRoute &sec,
                                                     uint32_t primaryOtg,
                                                     bool dscEnabled = false,
                                                     uint32_t dscPriPipe = 0xFFFFFFFFu,
                                                     uint32_t dscPartnerPipe = 0xFFFFFFFFu) {
	using namespace rdna4modeset;
	rdna4cold::Fault fault {};
	rdna4cold::Guard<Hw> guard { source, fault };
	const Hw hw = rdna4hdmiauto::guarded_dp_hw(guard);
	if (!hw.rdSeg || !hw.wrSeg || !hw.delayUs || !hw.dmubSubmit || sec.isDp ||
	    !rdna4hdmiauto::route_valid(sec) || sec.otg == primaryOtg) {
		return SecondaryFrlOff::Refused;
	}
	const uint32_t otg = sec.otg;
	const uint32_t dig = sec.dig;
	const uint32_t link = sec.link;
	const uint32_t ob = otg * kSeg2OtgStride;
	const uint32_t odmB = otg * kSeg2OdmStride;
	const uint32_t db = dig * kSeg2DigStride;
	const uint32_t be = link * kSeg2DigStride;
	const uint32_t muxReg = DCN41_SEG2_PHY_MUX0_CONTROL + link * DCN41_SEG2_PHY_MUX_STRIDE;
	const struct dcn41_hdmi_frl_io io { hw.cookie, hw.rdSeg, hw.wrSeg, hw.delayUs };

	const auto rd = [&](uint32_t seg, uint32_t off) { return hw.rdSeg(hw.cookie, seg, off); };
	const auto rmw = [&](uint32_t seg, uint32_t off, uint32_t clr, uint32_t set) {
		return rdna4cold::update(hw, seg, off, clr | set, set);
	};
	// A write is refused while another display transaction holds the lease, so retry briefly.
	const auto retry = [&](auto &&step) {
		for (uint32_t i = 0u; i < 3u; ++i) {
			if (step()) return true;
			if (fault.lost) return false;
			hw.delayUs(hw.cookie, 1000u);
		}
		return false;
	};

	// There is one HPO HDMI encoder. Touch it only if this PHY is the one attached to it.
	const uint32_t mux = rd(2u, muxReg);
	if (fault.lost) return SecondaryFrlOff::Lost;
	if ((mux & DCN41_PHY_MUX_ENC_TYPE_MASK) != DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL) {
		return SecondaryFrlOff::NotAttached;
	}
	const uint32_t charClk = rd(2u, DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL);
	if (fault.lost) return SecondaryFrlOff::Lost;
	if ((charClk & DCN41_HDMICHARCLK0_EN_MASK) != 0u &&
	    ((charClk & DCN41_HDMICHARCLK0_SRC_SEL_MASK) >> DCN41_HDMICHARCLK0_SRC_SEL_SHIFT) != link) {
		return SecondaryFrlOff::LeftLit;
	}
	// A head that changed from TMDS to FRL still has its DIG encoder enabled underneath.
	const uint32_t feSymClk = rd(1u, kSeg1SymClkAClkEn + dig);
	const uint32_t linkSymClk = rd(1u, kSeg1SymClkAClkEn + link);
	if (fault.lost) return SecondaryFrlOff::Lost;
	const bool feClocked = (feSymClk & 0x10u) != 0u;
	const bool beClocked = (linkSymClk & 1u) != 0u;

	// Stop CVTEM DSC EMP packets while the HPO stream clock is still on, then disable
	// the HPO stream encoder and OTG strictly BEFORE tearing down DSC/DSCCLK/ODM state.
	const uint32_t seClk = rd(3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL);
	if (fault.lost) return SecondaryFrlOff::Lost;
	if ((seClk & DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK) != 0u) {
		disable_hdmi_hpo_dsc_emp(&io);
		if (fault.lost) return SecondaryFrlOff::Lost;
	}

	if (!retry([&] { return dcn41_hpo_hdmi_stream_disable(&io, otg) == DCN41_FRL_OK; })) {
		return fault.lost ? SecondaryFrlOff::Lost : SecondaryFrlOff::LeftLit;
	}

	(void)rmw(2u, kSeg2Otg0Control + ob, 0x301u, 2u << 8);
	uint32_t elapsed = 0u;
	for (;;) {
		const uint32_t oc = rd(2u, kSeg2Otg0Control + ob);
		if (fault.lost || (oc & 0x10001u) == 0u || elapsed >= 35000u) break;
		const uint32_t step = (elapsed < 1000u) ? 100u : 1000u;
		hw.delayUs(hw.cookie, step);
		elapsed += step;
	}
	if (fault.lost) return SecondaryFrlOff::Lost;

	// Now that the HPO stream and OTG are stopped (and OTG/OPTC clocks are still on),
	// cleanly disable OPTC DSC, DSCC engines/DSCCLK, and any 2:1 ODM partner state.
	const bool hasPartner = (dscPartnerPipe < 4u && dscPartnerPipe != primaryOtg &&
	                         dscPartnerPipe != otg);
	if (dscEnabled || hasPartner) {
		const uint32_t priPipe = (dscPriPipe < 4u) ? dscPriPipe : otg;
		(void)configure_hdmi_hpo_dsc(hw, priPipe, otg, false, nullptr,
		                             hasPartner && dscPartnerPipe != priPipe, dscPartnerPipe);
		if (hasPartner) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + ob, 0u);
			(void)rmw(2u, rdna4hdmiauto::kSeg2OppPipe0Control +
			                  dscPartnerPipe * rdna4hdmiauto::kSeg2OppPipeStride,
			          1u, 0u);
		}
		if (fault.lost) return SecondaryFrlOff::Lost;
	}

	if (feClocked) {
		(void)rmw(2u, kSeg2Dig0FifoCtrl0 + db, 3u, 0u);
		(void)rmw(2u, kSeg2Dig0FeEnCntl + db, 1u, 0u);
		(void)rmw(2u, kSeg2Dig0FeClkCntl + db, 0x10u, 0u);
		(void)rmw(2u, kSeg2Dig0StreamMap + dig, 0x7u, 0u);
	}
	if (beClocked) {
		(void)rmw(2u, kSeg2Dig0BeCntl + be, 0x100u << dig, 0u);
		(void)rmw(2u, kSeg2Dig0BeEnCntl + be, 1u, 0u);
		(void)rmw(2u, kSeg2Dig0BeClkCntl + be, 0x10u, 0u);
	}

	const bool detached =
	    retry([&] { return dcn41_hpo_hdmi_link_disable(&io) == DCN41_FRL_OK; }) &&
	    retry([&] {
		    if (dcn41_hpo_hdmi_disable_char_clocks(&io, link) != DCN41_FRL_OK) return false;
		    const uint32_t m = rd(2u, muxReg);
		    const uint32_t c = rd(2u, DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL);
		    const uint32_t s = rd(2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + link);
		    return !fault.lost && (m & DCN41_PHY_MUX_ENC_TYPE_MASK) == DCN41_PHY_MUX_ENC_TYPE_DIG &&
		           (c & DCN41_HDMICHARCLK0_EN_MASK) == 0u && (s & DCN41_PHYSYMCLK_SRC_SEL_MASK) == 0u;
	    });
	if (fault.lost) return SecondaryFrlOff::Lost;
	if (!detached) return SecondaryFrlOff::LeftLit;

	rdna4dpms::DmubCmd phyOff {};
	const bool phyAnswered = build_dmub_hdmi_frl_phy_cmd(&phyOff, sec.link, sec.hpd, /*action=*/0u, 0u, 0u) &&
	                         hw.dmubSubmit(hw.cookie, phyOff.dw);

	(void)retry([&] { return dcn41_hpo_hdmi_disable_clocks(&io, otg, link) == DCN41_FRL_OK; });
	(void)rmw(2u, kSeg2Vtg0Control + otg, 1u << 31, 0u);
	(void)rmw(2u, rdna4hdmiauto::kSeg2OppPipe0Control + otg * rdna4hdmiauto::kSeg2OppPipeStride, 1u, 0u);
	(void)rmw(2u, kSeg2Otg0ClkCtrl + ob, 3u, 0u);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB, 0xffff0000u);
	(void)rmw(2u, kSeg2OptcInClkCtrl + odmB, 3u, 0u);
	(void)rmw(1u, kSeg1Otg0PixRateCntl + otg * 4u, 0x1090u, 0u);
	(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Phase + otg * 4u, 0u);
	(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Modulo + otg * 4u, 0u);
	(void)rmw(1u, rdna4hdmiauto::kSeg1DtbclkPCntl, DCN41_DTBCLK_P_EN_MASK(otg), 0u);
	// DCCG_GATE_DISABLE_CNTL3 SYMCLK32_SE/LE bits belong exclusively to DP 128b/132b HPO;
	// dcn41_hpo_hdmi_disable_clocks() already cleared HDMISTREAMCLK0_GATE_DISABLE above.
	(void)rmw(1u, rdna4hdmiauto::kSeg1DccgGateDisable5, 1u << otg, 0u);
	if (feClocked) (void)rmw(1u, kSeg1SymClkAClkEn + dig, 0x710u, 0u);
	if (beClocked) (void)rmw(1u, kSeg1SymClkAClkEn + link, 1u, 0u);
	if (fault.lost) return SecondaryFrlOff::Lost;
	return phyAnswered ? SecondaryFrlOff::Off : SecondaryFrlOff::PhyNoAnswer;
}

// Turn a secondary head off. DisplayPort and TMDS heads use the DIG teardown unchanged.
// Returns false only when the registers are unavailable or the route is refused, so a
// missing firmware answer on one head does not stop the teardown of the others.
inline bool disable_secondary_head_hw(const rdna4modeset::Hw &source,
                                      const rdna4hdmiauto::SecondaryRoute &sec,
                                      uint32_t primaryOtg, bool frl,
                                      uint8_t dpRateCode, uint8_t dpLanes,
                                      SecondaryFrlOff *frlOut = nullptr,
                                      bool dscEnabled = false,
                                      uint32_t dscPriPipe = 0xFFFFFFFFu,
                                      uint32_t dscPartnerPipe = 0xFFFFFFFFu,
                                      uint32_t hpoSe = 0xFFFFFFFFu,
                                      uint32_t hpoLe = 0xFFFFFFFFu) {
	if (sec.isDp || !frl) {
		return rdna4hdmiauto::disable_secondary_link_hw(
		    source, sec, primaryOtg, dpRateCode, dpLanes, dscEnabled, dscPriPipe, dscPartnerPipe,
		    hpoSe, hpoLe);
	}
	const SecondaryFrlOff off = disable_secondary_frl_link_hw(
	    source, sec, primaryOtg, dscEnabled, dscPriPipe, dscPartnerPipe);
	if (frlOut) *frlOut = off;
	if (off != SecondaryFrlOff::NotAttached) {
		return off != SecondaryFrlOff::Lost && off != SecondaryFrlOff::Refused;
	}
	// Recorded as FRL but not on the HPO encoder: either already off, or lit through the DIG.
	const uint32_t fe = source.rdSeg(source.cookie, 1u, rdna4modeset::kSeg1SymClkAClkEn + sec.dig);
	if (fe == UINT32_MAX) return false;
	const uint32_t phy = source.rdSeg(source.cookie, 1u, rdna4modeset::kSeg1SymClkAClkEn + sec.link);
	if (phy == UINT32_MAX) return false;
	if ((fe & 0x10u) == 0u && (phy & 1u) == 0u) return true;
	return rdna4hdmiauto::disable_secondary_link_hw(
	    source, sec, primaryOtg, dpRateCode, dpLanes, dscEnabled, dscPriPipe, dscPartnerPipe,
	    hpoSe, hpoLe);
}

} // namespace rdna4hdmifrl
