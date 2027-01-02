// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn41_sec_dp_pure.h: Secondary DisplayPort 8b/10b + 128b/132b UHBR, DSC 1.2a,
// detached-plane 2:1 ODM combine, and DPMS D3 link lifecycle.
#ifndef GARNET_DCN41_SEC_DP_PURE_H

#include "dcn41_hdmi_auto_pure.h"

#ifndef GARNET_DCN41_SEC_DP_PURE_H
#define GARNET_DCN41_SEC_DP_PURE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "dcn41_ddc_pad_pure.h"
#include "dcn41_dpms_pure.h"
#include "dcn41_modeset.h"
#include "dcn41_uhbr_pure.h"
#include "dp_edid_aux.h"
#include "edid_modes_pure.h"

namespace rdna4secdp {

constexpr bool dp_dsc_boot_arg_enabled(bool present, uint32_t val) {
	return !present || val != 0u;
}

inline rdna4aux::DpcdCaps apply_board_cap_to_dpcd(const rdna4aux::DpcdCaps &raw,
                                                  uint32_t maxLinkRateMbps) {
	rdna4aux::DpcdCaps out = raw;
	if (maxLinkRateMbps != 0u) {
		out.boardMaxMbps = (out.boardMaxMbps != 0u && out.boardMaxMbps < maxLinkRateMbps)
		                       ? out.boardMaxMbps
		                       : maxLinkRateMbps;
	}
	if (out.boardMaxMbps != 0u && out.boardMaxMbps < 10000u) {
		const uint8_t cap8b = rdna4hdmiauto::dp_rate_code_for_max_mbps(out.boardMaxMbps);
		if (out.maxLinkRate != 0u && out.maxLinkRate != 0xffu && out.maxLinkRate > cap8b) {
			out.maxLinkRate = cap8b;
		}
		if (out.extMaxLinkRate != 0u && out.extMaxLinkRate != 0xffu && out.extMaxLinkRate > cap8b) {
			out.extMaxLinkRate = cap8b;
		}
		if (out.lttprPresent && out.lttprMaxLinkRate > cap8b) {
			out.lttprMaxLinkRate = cap8b;
		}
	}
	return out;
}

struct HpoEncoderExclusion {
	uint8_t usedStreamEncMask { 0u };
	uint8_t usedLinkEncMask { 0u };
};

constexpr void note_hpo_encoder_in_use(HpoEncoderExclusion *excl, uint32_t se, uint32_t le) {
	if (!excl) return;
	if (se < 4u) excl->usedStreamEncMask = static_cast<uint8_t>(excl->usedStreamEncMask | (1u << se));
	if (le < 4u) excl->usedLinkEncMask = static_cast<uint8_t>(excl->usedLinkEncMask | (1u << le));
}

constexpr bool resolve_secondary_hpo_encoders(uint32_t secOtg,
                                              uint32_t secLink,
                                              const HpoEncoderExclusion &excl,
                                              uint32_t *outSe = nullptr,
                                              uint32_t *outLe = nullptr) {
	if (secOtg >= 4u || secLink >= 4u) return false;
	const uint32_t se = secOtg & 3u;
	const uint32_t le = secLink & 3u;
	if ((excl.usedStreamEncMask & (1u << se)) != 0u) return false;
	if ((excl.usedLinkEncMask & (1u << le)) != 0u) return false;
	if (outSe) *outSe = se;
	if (outLe) *outLe = le;
	return true;
}

inline rdna4aux::ActiveOutput make_secondary_dp_output(const rdna4hdmiauto::SecondaryRoute &sec,
                                                       bool isHpo,
                                                       uint32_t se = 0u,
                                                       uint32_t le = 0u) {
	rdna4aux::ActiveOutput out = rdna4hdmiauto::active_output_for_route(sec, false);
	if (out.found && out.isDp && isHpo) {
		out.isHpo = true;
		out.outMux = rdna4uhbr::kOtgOutMuxHpoDp;
		out.hpoStreamEnc = se & 3u;
		out.hpoLinkEnc = le & 3u;
	}
	return out;
}

// Primary HPO DP stores stream bpc and DSC state in DP_SYM32_ENC_VID_PIXEL_FORMAT,
// leaving DIO DP_PIXEL_FORMAT stale from boot or an earlier 8b/10b mode.
constexpr void decode_primary_dp_stream_format(bool priIsHpo,
                                               uint32_t priHpoPixFmt,
                                               uint32_t priDioPixFmt,
                                               uint8_t *outBpc,
                                               bool *outDscEnabled) {
	uint8_t bpc = 8u;
	bool dsc = false;
	if (priIsHpo) {
		if (priHpoPixFmt != 0xffffffffu) {
			dsc = (priHpoPixFmt & 1u) != 0u;
			const uint32_t depthCode = (priHpoPixFmt >> 8) & 3u;
			bpc = (depthCode == 2u) ? 10u : ((depthCode == 3u) ? 12u : 8u);
		}
	} else if (priDioPixFmt != 0xffffffffu) {
		dsc = (priDioPixFmt & 1u) != 0u;
		bpc = rdna4modeset::decodeDpPixelFormatBpc(priDioPixFmt);
	}
	if (outBpc) *outBpc = bpc;
	if (outDscEnabled) *outDscEnabled = dsc;
}

struct SecDpPlan {
	bool     ok { false };
	bool     useUhbr { false };
	bool     useDsc { false };
	bool     useFec { false };
	bool     useOdmCombine { false };
	uint8_t  bpc { 8u };
	uint8_t  linkRate { 0u };
	uint8_t  lanes { 0u };
	uint8_t  dscSlicesH { 0u };
	uint8_t  dscLineBufDepth { 0u };
	uint8_t  dscVersionMinor { 2u };
	bool     dscBlockPred { false };
	uint16_t dscSliceHeight { 0u };
	uint16_t dscBppX16 { 0u };
	uint32_t needDispClkKhz { 0u };
	uint32_t needDppClkKhz { 0u };
};

struct SecDpPlanLadder {
	static constexpr size_t kMaxRungs = 8u;
	SecDpPlan rungs[kMaxRungs] {};
	size_t count { 0u };
};

// Build an on-demand secondary DP plan ladder for `t`:
//   1. Uncompressed 8b/10b DIO at full sink lanes (RBR -> HBR1 -> HBR2 -> HBR3);
//   2. Uncompressed 128b/132b UHBR at full sink lanes (UHBR10 -> UHBR13.5 -> UHBR20);
//   3. Compressed DSC 1.2a (lowest sufficient UHBR+DSC on UHBR sinks, else 8b/10b+FEC+DSC),
//      preferring single-engine DSC before escalating to 2:1 ODM Dual-DSC;
//   4. Monotonic lower-rate fallback rungs (plus reduced-lane 8b/10b last resort).
__attribute__((noinline))
inline SecDpPlanLadder build_sec_dp_plan_ladder(const rdna4edidmodes::DetailedTiming &t,
                                                const rdna4aux::DpcdCaps &rawDpcd,
                                                uint32_t maxLinkRateMbps,
                                                uint32_t maxDispClkKhz,
                                                uint32_t maxDppClkKhz,
                                                uint8_t desiredBpc,
                                                bool allowSdrBpcFallback,
                                                bool allowUhbr,
                                                bool allowDsc,
                                                bool allowDualDsc) {
	SecDpPlanLadder ladder {};
	if (!t.width || !t.height || !t.pixelClockHz || !rawDpcd.valid) return ladder;

	const rdna4aux::DpcdCaps dpcd = apply_board_cap_to_dpcd(rawDpcd, maxLinkRateMbps);
	const uint8_t maxLanes = rdna4modeset::effectiveMaxLanes(dpcd);
	const uint8_t max8bRate = rdna4modeset::effectiveMax8b10bRate(dpcd);
	const uint8_t uhbrMask = allowUhbr ? rdna4aux::validatedUhbrRatesMask(dpcd) : 0u;
	const bool uhbrOk = (uhbrMask != 0u) && (maxLanes > 0u);
	if (maxLanes == 0u || (max8bRate < 0x06u && !uhbrOk)) return ladder;
	if (rdna4aux::dpcdBranchHasNoSink(dpcd)) return ladder;

	const uint32_t pclkKhz = static_cast<uint32_t>((t.pixelClockHz + 999ULL) / 1000ULL);
	const uint32_t needDisp1 = static_cast<uint32_t>((static_cast<uint64_t>(pclkKhz) * 105ULL + 99ULL) / 100ULL);
	const uint32_t needDpp1  = static_cast<uint32_t>((static_cast<uint64_t>(pclkKhz) * 103ULL + 99ULL) / 100ULL);
	const uint32_t halfPclk  = (pclkKhz + 1u) / 2u;
	const uint32_t needDisp2 = static_cast<uint32_t>((static_cast<uint64_t>(halfPclk) * 105ULL + 99ULL) / 100ULL);
	const uint32_t needDpp2  = static_cast<uint32_t>((static_cast<uint64_t>(halfPclk) * 103ULL + 99ULL) / 100ULL);

	const bool singlePipeOk = (t.width <= rdna4modeset::kDcn41MaxSliceWidth) &&
	                          (maxDispClkKhz == 0u || needDisp1 <= maxDispClkKhz) &&
	                          (maxDppClkKhz == 0u || needDpp1 <= maxDppClkKhz);
	const bool odmPipeOk = allowDualDsc &&
	                       rdna4modeset::h_timing_divisible_by_2(t) &&
	                       (t.width / 2u <= rdna4modeset::kDcn41MaxSliceWidth) &&
	                       (maxDispClkKhz == 0u || needDisp2 <= maxDispClkKhz) &&
	                       (maxDppClkKhz == 0u || needDpp2 <= maxDppClkKhz);
	if (!singlePipeOk && !odmPipeOk) return ladder;
	const bool mustUseOdm = !singlePipeOk;

	const uint8_t topBpc = rdna4aux::pconEffectiveMaxBpc(
	    dpcd, rdna4modeset::normalizeLinkBpc(desiredBpc));
	const uint8_t floorBpc = allowSdrBpcFallback ? 8u : topBpc;
	if (topBpc < floorBpc) return ladder;

	const bool dscAllowed = allowDsc && dpcd.dscSupported && rdna4aux::pconAllowsDsc(dpcd);
	static constexpr uint8_t k8bAsc[4]  = { 0x06u, 0x0au, 0x14u, 0x1eu };
	static constexpr uint8_t k8bDesc[4] = { 0x1eu, 0x14u, 0x0au, 0x06u };
	static constexpr uint8_t kUhbrAsc[3] = {
		rdna4aux::kDpLinkRateUhbr10,
		rdna4aux::kDpLinkRateUhbr13_5,
		rdna4aux::kDpLinkRateUhbr20,
	};
	static constexpr uint8_t kUhbrDesc[3] = {
		rdna4aux::kDpLinkRateUhbr20,
		rdna4aux::kDpLinkRateUhbr13_5,
		rdna4aux::kDpLinkRateUhbr10,
	};
	static constexpr uint32_t kDscBppOrder[4] = { 15u, 12u, 10u, 8u };

	auto pconAllows = [&](uint8_t bpc) -> bool {
		return t.pixelClockHz <= rdna4aux::pconEffectiveMaxPixelClockHz(dpcd, bpc);
	};

	auto makeBasePlan = [&](bool odm) -> SecDpPlan {
		SecDpPlan p {};
		p.ok = true;
		p.useOdmCombine = odm;
		p.needDispClkKhz = odm ? needDisp2 : needDisp1;
		p.needDppClkKhz  = odm ? needDpp2 : needDpp1;
		return p;
	};

	auto tryUncompAt = [&](bool isUhbr, uint8_t rate, uint8_t lanes, uint8_t bpc, SecDpPlan *outPlan) -> bool {
		if (!pconAllows(bpc)) return false;
		if (isUhbr) {
			if (!uhbrOk || !rdna4aux::dpcdSupportsUhbrRate(dpcd, rate)) return false;
			const uint64_t streamKbps = rdna4uhbr::uhbrStreamKbps(t, bpc, false, 0u, 0u);
			if (!rdna4modeset::uhbrLinkFitsBandwidth(
			        rate, lanes, rdna4aux::requiredRgbKbps(t.pixelClockHz, bpc),
			        rdna4uhbr::kUhbrSpreadMarginPermille, 1000ULL) ||
			    !rdna4uhbr::computeUhbrPayloadSlots(streamKbps, rate, lanes).valid) {
				return false;
			}
		} else {
			if (rate > max8bRate) return false;
			const uint64_t rawRgbKbps = rdna4aux::requiredRgbKbps(t.pixelClockHz, bpc);
			if (!rdna4modeset::linkFitsBandwidth(rate, lanes, rawRgbKbps, 1003ULL, 1000ULL, false)) {
				return false;
			}
		}
		SecDpPlan p = makeBasePlan(mustUseOdm);
		p.useUhbr = isUhbr;
		p.bpc = bpc;
		p.linkRate = rate;
		p.lanes = lanes;
		*outPlan = p;
		return true;
	};

	auto tryDscAt = [&](bool isUhbr, uint8_t rate, uint8_t lanes, uint8_t bpc, SecDpPlan *outPlan) -> bool {
		if (!dscAllowed || !pconAllows(bpc)) return false;
		if (isUhbr) {
			if (!uhbrOk || !rdna4aux::dpcdSupportsUhbrRate(dpcd, rate)) return false;
		} else {
			if (rate > max8bRate || (dpcd.fecCap & 1u) == 0u) return false;
		}
		const uint32_t maxBpp = static_cast<uint32_t>(bpc) * 3u - 1u;
		for (uint32_t bpp : kDscBppOrder) {
			if (bpp > maxBpp) continue;
			rdna4modeset::DscValidatedConfig dscCfg {};
			bool dscOk = false;
			bool useOdmHere = mustUseOdm;
			if (!mustUseOdm) {
				dscOk = rdna4modeset::validateDscSinkCaps(t, dpcd, bpc, bpp * 16u, &dscCfg, false);
			}
			if (!dscOk && odmPipeOk) {
				dscOk = rdna4modeset::validateDscSinkCaps(t, dpcd, bpc, bpp * 16u, &dscCfg, true);
				if (dscOk) useOdmHere = true;
			}
			if (!dscOk) continue;

			if (isUhbr) {
				const uint64_t streamKbps =
				    rdna4uhbr::uhbrStreamKbps(t, bpc, true, dscCfg.slicesH, dscCfg.bppX16);
				const uint64_t dscKbps = (t.pixelClockHz * static_cast<uint64_t>(bpp) + 999ULL) / 1000ULL;
				if (!rdna4modeset::uhbrLinkFitsBandwidth(rate, lanes, dscKbps, 102ULL, 100ULL) ||
				    !rdna4uhbr::computeUhbrPayloadSlots(streamKbps, rate, lanes).valid) {
					continue;
				}
			} else {
				const uint64_t dscKbps = (t.pixelClockHz * static_cast<uint64_t>(bpp) + 999ULL) / 1000ULL;
				if (!rdna4modeset::linkFitsBandwidth(rate, lanes, dscKbps, 102ULL, 100ULL, /*fecOverhead=*/true)) {
					continue;
				}
			}

			const bool needDualOdm = useOdmHere || (dscCfg.slicesH > 4u);
			if (needDualOdm && !odmPipeOk) continue;

			SecDpPlan p = makeBasePlan(needDualOdm);
			p.useUhbr = isUhbr;
			p.useDsc = true;
			p.useFec = !isUhbr;
			p.bpc = bpc;
			p.linkRate = rate;
			p.lanes = lanes;
			p.dscSlicesH = static_cast<uint8_t>(dscCfg.slicesH);
			p.dscSliceHeight = static_cast<uint16_t>(dscCfg.sliceHeight);
			p.dscBppX16 = static_cast<uint16_t>(dscCfg.bppX16);
			p.dscLineBufDepth = static_cast<uint8_t>(dscCfg.lineBufDepth);
			p.dscVersionMinor = static_cast<uint8_t>(dscCfg.dscVersionMinor);
			p.dscBlockPred = dscCfg.blockPredEnable;
			*outPlan = p;
			return true;
		}
		return false;
	};

	auto appendUnique = [&](const SecDpPlan &cand) {
		if (!cand.ok || ladder.count >= SecDpPlanLadder::kMaxRungs) return;
		for (size_t i = 0u; i < ladder.count; ++i) {
			const SecDpPlan &e = ladder.rungs[i];
			if (e.useUhbr == cand.useUhbr && e.linkRate == cand.linkRate &&
			    e.lanes == cand.lanes && e.useDsc == cand.useDsc &&
			    e.bpc == cand.bpc && e.dscBppX16 == cand.dscBppX16 &&
			    e.useOdmCombine == cand.useOdmCombine) {
				return;
			}
		}
		ladder.rungs[ladder.count++] = cand;
	};

	static constexpr uint8_t kBpcOrder[3] = { 12u, 10u, 8u };
	SecDpPlan primary {};
	for (uint8_t bpc : kBpcOrder) {
		if (bpc > topBpc || bpc < floorBpc) continue;
		for (uint8_t r : k8bAsc) {
			if (r > max8bRate) break;
			if (tryUncompAt(false, r, maxLanes, bpc, &primary)) break;
		}
		if (primary.ok) break;
		if (uhbrOk) {
			for (uint8_t r : kUhbrAsc) {
				if (tryUncompAt(true, r, maxLanes, bpc, &primary)) break;
			}
			if (primary.ok) break;
		}
		if (dscAllowed) {
			if (uhbrOk) {
				for (uint8_t r : kUhbrAsc) {
					if (tryDscAt(true, r, maxLanes, bpc, &primary)) break;
				}
				if (primary.ok) break;
			}
			for (uint8_t r : k8bAsc) {
				if (r > max8bRate) break;
				if (tryDscAt(false, r, maxLanes, bpc, &primary)) break;
			}
			if (primary.ok) break;
		}
	}
	if (!primary.ok) return ladder;
	appendUnique(primary);

	auto appendBestForRate = [&](bool isUhbr, uint8_t rate, uint8_t lanes) -> bool {
		SecDpPlan cand {};
		for (uint8_t bpc : kBpcOrder) {
			if (bpc > topBpc || bpc < floorBpc) continue;
			if (tryUncompAt(isUhbr, rate, lanes, bpc, &cand) ||
			    tryDscAt(isUhbr, rate, lanes, bpc, &cand)) {
				appendUnique(cand);
				return true;
			}
		}
		return false;
	};

	const uint32_t priKbps = rdna4aux::linkCodeToRateKbps(primary.linkRate);
	// If primary is uncompressed UHBR (e.g. UHBR13.5), also allow same-rate UHBR+DSC or lower UHBR rates.
	if (primary.useUhbr && uhbrOk) {
		if (!primary.useDsc) {
			SecDpPlan sameRateDsc {};
			for (uint8_t bpc : kBpcOrder) {
				if (bpc > topBpc || bpc < floorBpc) continue;
				if (tryDscAt(true, primary.linkRate, maxLanes, bpc, &sameRateDsc)) {
					appendUnique(sameRateDsc);
					break;
				}
			}
		}
		for (uint8_t r : kUhbrDesc) {
			if (!rdna4aux::dpcdSupportsUhbrRate(dpcd, r)) continue;
			if (rdna4aux::linkCodeToRateKbps(r) >= priKbps) continue;
			(void)appendBestForRate(true, r, maxLanes);
		}
	}

	for (uint8_t r : k8bDesc) {
		if (r > max8bRate) continue;
		if (!primary.useUhbr && rdna4aux::linkCodeToRateKbps(r) >= priKbps) continue;
		(void)appendBestForRate(false, r, maxLanes);
	}

	for (uint8_t lanes = maxLanes / 2u; lanes >= 1u; lanes /= 2u) {
		for (uint8_t r : k8bDesc) {
			if (r <= max8bRate && appendBestForRate(false, r, lanes)) break;
		}
	}

	return ladder;
}

inline SecDpPlan plan_sec_dp_mode(const rdna4edidmodes::DetailedTiming &t,
                                  const rdna4aux::DpcdCaps &rawDpcd,
                                  uint32_t maxLinkRateMbps,
                                  uint32_t maxDispClkKhz,
                                  uint32_t maxDppClkKhz,
                                  uint8_t desiredBpc,
                                  bool allowSdrBpcFallback,
                                  bool allowUhbr,
                                  bool allowDsc,
                                  bool allowDualDsc) {
	const SecDpPlanLadder ladder = build_sec_dp_plan_ladder(
	    t, rawDpcd, maxLinkRateMbps, maxDispClkKhz, maxDppClkKhz,
	    desiredBpc, allowSdrBpcFallback, allowUhbr, allowDsc, allowDualDsc);
	return (ladder.count > 0u) ? ladder.rungs[0] : SecDpPlan {};
}

inline void apply_plan_to_negotiated_mode(const rdna4edidmodes::DetailedTiming &t,
                                          const SecDpPlan &plan,
                                          bool hdrEnabled,
                                          rdna4hdmiauto::HdmiNegotiatedMode *out) {
	if (!out) return;
	out->ok = plan.ok;
	out->reason = plan.ok ? rdna4hdmiauto::Reason::Ok : rdna4hdmiauto::Reason::NoSafeMode;
	out->timing = t;
	out->pixelClockKhz = static_cast<uint32_t>((t.pixelClockHz + 500ULL) / 1000ULL);
	out->bpc = plan.bpc;
	out->hdrEnabled = hdrEnabled && (plan.bpc >= 10u);
	out->dscEnabled = plan.useDsc;
	out->dscSlices = plan.useDsc ? plan.dscSlicesH : 0u;
	out->dscBppX16 = plan.useDsc ? plan.dscBppX16 : 0u;
	out->isHdmiMode = false;
	out->isDp = true;
	out->dpLinkRate = plan.linkRate;
	out->dpLanes = plan.lanes;
	out->matchedAbi2Index = rdna4hdmiauto::abi2_index_for_timing(t);
}

// Cold-start secondary DP mode selection (8bpc SDR single-pipe, with on-demand DIO 8b/10b,
// uncompressed 128b/132b UHBR, and single-engine DSC 1.2a when enabled).
__attribute__((noinline))
inline rdna4hdmiauto::HdmiNegotiatedMode probe_and_select_sec_dp_mode(
    const uint8_t *edid,
    size_t edidBytes,
    const rdna4aux::DpcdCaps &rawDpcd,
    uint32_t maxLinkRateMbps = 0u,
    bool allowUhbr = false,
    bool allowDsc = false,
    uint32_t maxDispClkKhz = 0u,
    uint32_t maxDppClkKhz = 0u) {
	rdna4hdmiauto::HdmiNegotiatedMode res {};
	if (!edid || edidBytes < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(edid)) {
		res.reason = rdna4hdmiauto::Reason::BadEdid;
		return res;
	}
	const rdna4aux::DpcdCaps dpcd = apply_board_cap_to_dpcd(rawDpcd, maxLinkRateMbps);
	const uint8_t lanes = rdna4modeset::effectiveMaxLanes(dpcd);
	const uint8_t sink8b = rdna4modeset::effectiveMax8b10bRate(dpcd);
	const uint8_t uhbrMask = allowUhbr ? rdna4aux::validatedUhbrRatesMask(dpcd) : 0u;
	if (!dpcd.valid || lanes == 0u || (sink8b < 0x06u && uhbrMask == 0u)) {
		res.reason = rdna4hdmiauto::Reason::NoSafeMode;
		return res;
	}
	if (rdna4aux::dpcdBranchHasNoSink(dpcd)) {
		res.reason = rdna4hdmiauto::Reason::Unplugged;
		return res;
	}

	rdna4edidmodes::DetailedTiming scratch[6] {};
	size_t candCount = 0u;
	bool haveBest = false;
	rdna4edidmodes::DetailedTiming bestTiming {};
	SecDpPlan bestPlan {};
	uint64_t bestScore = 0ULL;

	auto considerCand = [&](const rdna4edidmodes::DetailedTiming &t) {
		if (candCount >= 64u) return;
		if (t.interlaced || !t.pixelClockHz || !t.width || !t.height || !t.hBlank || !t.vBlank) return;
		if (t.hSyncOffset + t.hSyncWidth > t.hBlank || t.vSyncOffset + t.vSyncWidth > t.vBlank) return;
		candCount++;
		if (t.width < 640u || t.height < 480u || t.width > 7680u || t.height > 4320u) return;
		const uint32_t mhz = t.refreshMilliHz();
		if (mhz < 24000u || mhz > 360000u) return;
		const SecDpPlan plan = plan_sec_dp_mode(
		    t, dpcd, maxLinkRateMbps, maxDispClkKhz, maxDppClkKhz,
		    /*desiredBpc=*/8u, /*allowSdrBpcFallback=*/true,
		    allowUhbr, allowDsc, /*allowDualDsc=*/false);
		if (!plan.ok) return;

		const uint64_t score = rdna4hdmiauto::mode_rank_score(t, false);
		if (!haveBest || score > bestScore) {
			haveBest = true;
			bestTiming = t;
			bestPlan = plan;
			bestScore = score;
		}
	};

	const size_t nBase = rdna4edidmodes::parseBaseBlock(edid, scratch, 4u, nullptr);
	for (size_t i = 0u; i < nBase; ++i) considerCand(scratch[i]);

	size_t blockIndices[rdna4edidmodes::MaxBlocks] {};
	const size_t validBlocks = rdna4edidmodes::readExtensions(edid, edidBytes, blockIndices);
	for (size_t b = 1u; b < validBlocks; ++b) {
		const uint8_t *ext = edid + blockIndices[b] * rdna4edidmodes::BlockSize;
		if (ext[0] == 0x02u) {
			const size_t nCta = rdna4edidmodes::parseCtaBlock(ext, scratch, 6u);
			for (size_t i = 0u; i < nCta; ++i) considerCand(scratch[i]);
			rdna4edidmodes::forEachCtaVic(ext, [&](const rdna4edidmodes::DetailedTiming &vt) -> bool {
				considerCand(vt);
				return candCount < 64u;
			});
		} else if (ext[0] == 0x70u) {
			(void)rdna4edidmodes::forEachDisplayIdTiming(ext, [&](const rdna4edidmodes::DetailedTiming &dt) -> bool {
				considerCand(dt);
				return candCount < 64u;
			});
		}
	}

	if (!haveBest) {
		res.reason = rdna4hdmiauto::Reason::NoSafeMode;
		return res;
	}
	apply_plan_to_negotiated_mode(bestTiming, bestPlan, /*hdrEnabled=*/false, &res);
	return res;
}

__attribute__((noinline))
inline void build_sec_dp_cold_ladder_into(const uint8_t *edid,
                                          size_t edidBytes,
                                          const rdna4aux::DpcdCaps &rawDpcd,
                                          uint32_t maxLinkRateMbps,
                                          rdna4hdmiauto::SecondaryFallbackLadder *outPtr,
                                          bool allowUhbr = false,
                                          bool allowDsc = false,
                                          uint32_t maxDispClkKhz = 0u,
                                          uint32_t maxDppClkKhz = 0u) {
	if (!outPtr) return;
	rdna4hdmiauto::reset_fallback_ladder(outPtr);
	rdna4hdmiauto::SecondaryFallbackLadder &out = *outPtr;
	const rdna4aux::DpcdCaps dpcd = apply_board_cap_to_dpcd(rawDpcd, maxLinkRateMbps);
	const rdna4hdmiauto::HdmiNegotiatedMode primary = probe_and_select_sec_dp_mode(
	    edid, edidBytes, dpcd, maxLinkRateMbps, allowUhbr, allowDsc, maxDispClkKhz, maxDppClkKhz);
	if (!primary.ok) {
		out.failReason = primary.reason;
		return;
	}
	out.modes[out.count++] = primary;
	out.failReason = rdna4hdmiauto::Reason::Ok;

	rdna4edidmodes::DetailedTiming scratch[6] {};
	auto considerLower = [&](const rdna4edidmodes::DetailedTiming &t) {
		if (t.interlaced || !t.pixelClockHz || !t.width || !t.height || !t.hBlank || !t.vBlank) return;
		if (t.hSyncOffset + t.hSyncWidth > t.hBlank || t.vSyncOffset + t.vSyncWidth > t.vBlank) return;
		const uint64_t pclkKhz64 = (t.pixelClockHz + 500ULL) / 1000ULL;
		if (pclkKhz64 == 0ULL || pclkKhz64 >= primary.pixelClockKhz) return;
		if (t.width < 640u || t.height < 480u || t.width > 7680u || t.height > 4320u) return;
		const uint32_t mhz = t.refreshMilliHz();
		if (mhz < 24000u || mhz > 360000u) return;
		const SecDpPlan plan = plan_sec_dp_mode(
		    t, dpcd, maxLinkRateMbps, maxDispClkKhz, maxDppClkKhz,
		    /*desiredBpc=*/8u, /*allowSdrBpcFallback=*/true,
		    allowUhbr, allowDsc, /*allowDualDsc=*/false);
		if (!plan.ok) return;
		rdna4hdmiauto::HdmiNegotiatedMode m {};
		apply_plan_to_negotiated_mode(t, plan, /*hdrEnabled=*/false, &m);
		rdna4hdmiauto::insert_descending_fallback_rung(out, m, false);
	};

	const size_t nBase = rdna4edidmodes::parseBaseBlock(edid, scratch, 4u, nullptr);
	for (size_t i = 0u; i < nBase; ++i) considerLower(scratch[i]);
	size_t blockIndices[rdna4edidmodes::MaxBlocks] {};
	const size_t validBlocks = rdna4edidmodes::readExtensions(edid, edidBytes, blockIndices);
	for (size_t b = 1u; b < validBlocks; ++b) {
		const uint8_t *ext = edid + blockIndices[b] * rdna4edidmodes::BlockSize;
		if (ext[0] == 0x02u) {
			const size_t nCta = rdna4edidmodes::parseCtaBlock(ext, scratch, 6u);
			for (size_t i = 0u; i < nCta; ++i) considerLower(scratch[i]);
			size_t vicSeen = 0u;
			rdna4edidmodes::forEachCtaVic(ext, [&](const rdna4edidmodes::DetailedTiming &vt) -> bool {
				considerLower(vt);
				return ++vicSeen < 12u;
			});
		} else if (ext[0] == 0x70u) {
			(void)rdna4edidmodes::forEachDisplayIdTiming(
			    ext,
			    [&](const rdna4edidmodes::DetailedTiming &dt) -> bool {
				    considerLower(dt);
				    return true;
			    },
			    12u);
		}
	}
}

struct SecDpBringupOptions {
	uint32_t primaryPipe { 0xffffffffu };
	uint32_t partnerPipe { 0xffffffffu };
	bool     odmCombine { false };
	bool     allowUhbrFallbackToDio { true };
	HpoEncoderExclusion hpoExclusion {};
};

inline bool valid_sec_dp_rate_code(uint8_t rateCode) {
	return rdna4aux::isUhbrRateCode(rateCode) ||
	       rateCode == 0x06u || rateCode == 0x0au || rateCode == 0x14u || rateCode == 0x1eu;
}

namespace detail {

__attribute__((noinline))
inline bool compute_sec_dp_dsc_params(const rdna4aux::DpcdCaps &dpcd,
                                      const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                      uint8_t wireBpc,
                                      bool useOdm,
                                      rdna4modeset::DscParams *outParams) {
	rdna4modeset::DscSinkStatic dscStat {};
	const uint32_t sliceH = rdna4modeset::chooseDscSliceHeight(mode.timing.height);
	return outParams && mode.dscSlices != 0u && mode.dscBppX16 != 0u &&
	       rdna4modeset::validateDscSinkStatic(dpcd, wireBpc, mode.dscBppX16, &dscStat, useOdm) &&
	       rdna4modeset::computeDscParams(mode.timing.width, mode.timing.height, mode.dscSlices, sliceH,
	                                      dscStat.lineBufDepth, outParams,
	                                      dscStat.blockPredEnable, dscStat.dscVersionMinor,
	                                      wireBpc, mode.dscBppX16);
}

__attribute__((noinline))
inline bool validate_sec_dp_dsc_slice_width(const rdna4aux::DpcdCaps &dpcd,
                                            const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                            uint8_t wireBpc,
                                            bool useOdm,
                                            uint32_t *outSliceW) {
	rdna4modeset::DscParams p {};
	if (!compute_sec_dp_dsc_params(dpcd, mode, wireBpc, useOdm, &p)) return false;
	if (outSliceW) *outSliceW = p.sliceWidth;
	return true;
}

__attribute__((noinline))
inline bool program_sec_dp_dsc_hw_stage(const rdna4modeset::Hw &hw,
                                        const rdna4aux::ActiveOutput &targetOut,
                                        const rdna4aux::DpcdCaps &dpcd,
                                        const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                        uint8_t wireBpc,
                                        bool useOdm,
                                        uint32_t partnerPipe,
                                        uint32_t priPipe) {
	rdna4modeset::DscParams p {};
	if (!compute_sec_dp_dsc_params(dpcd, mode, wireBpc, useOdm, &p)) return false;
	return rdna4modeset::configureDscHardware(hw, targetOut, true, &p, partnerPipe, priPipe);
}

__attribute__((noinline))
inline void program_sec_dp_optc_dsc_stage(const rdna4modeset::Hw &hw,
                                          uint32_t otg,
                                          const rdna4aux::DpcdCaps &dpcd,
                                          const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                          uint8_t wireBpc,
                                          bool useOdm) {
	if (!mode.dscEnabled) {
		rdna4modeset::configureOptcDsc(hw, otg, false, nullptr, false);
		return;
	}
	rdna4modeset::DscParams p {};
	if (compute_sec_dp_dsc_params(dpcd, mode, wireBpc, useOdm, &p)) {
		rdna4modeset::configureOptcDsc(hw, otg, true, &p, false);
	}
}

__attribute__((noinline))
inline bool train_sec_dp_uhbr_stage(const rdna4modeset::Hw &hw,
                                    const rdna4uhbr::HpoHw &hpoHw,
                                    const rdna4aux::ActiveOutput &hpoOut,
                                    const rdna4aux::DpcdCaps &dpcd,
                                    const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                    uint8_t wireBpc,
                                    uint32_t hpoSe,
                                    uint32_t hpoLe,
                                    uint8_t *trainedRateOut,
                                    bool *auxDeadOut) {
	const uint64_t streamKbps = rdna4uhbr::uhbrStreamKbps(
	    mode.timing, wireBpc, mode.dscEnabled,
	    mode.dscEnabled ? mode.dscSlices : 0u,
	    mode.dscEnabled ? mode.dscBppX16 : 0u);
	const uint16_t hblankSym = rdna4uhbr::computeHblankMinSymbolWidth(mode.timing, streamKbps);
	static constexpr uint8_t kUhbrDesc[3] = {
		rdna4aux::kDpLinkRateUhbr20,
		rdna4aux::kDpLinkRateUhbr13_5,
		rdna4aux::kDpLinkRateUhbr10,
	};
	const uint32_t startKbps = rdna4aux::linkCodeToRateKbps(mode.dpLinkRate);
	if (auxDeadOut) *auxDeadOut = false;
	for (uint8_t candRate : kUhbrDesc) {
		if (rdna4aux::linkCodeToRateKbps(candRate) > startKbps) continue;
		if (!rdna4aux::dpcdSupportsUhbrRate(dpcd, candRate)) continue;
		const uint64_t bwReq = mode.dscEnabled
		                           ? ((mode.timing.pixelClockHz * static_cast<uint64_t>(mode.dscBppX16) + 15999ULL) / 16000ULL)
		                           : rdna4aux::requiredRgbKbps(mode.timing.pixelClockHz, wireBpc);
		const uint64_t mNum = mode.dscEnabled ? 102ULL : rdna4uhbr::kUhbrSpreadMarginPermille;
		const uint64_t mDen = mode.dscEnabled ? 100ULL : 1000ULL;
		if (!rdna4modeset::uhbrLinkFitsBandwidth(candRate, mode.dpLanes, bwReq, mNum, mDen)) continue;
		const rdna4uhbr::PayloadPlan pp =
		    rdna4uhbr::computeUhbrPayloadSlots(streamKbps, candRate, mode.dpLanes);
		if (!pp.valid) continue;

		(void)rdna4uhbr::wakeUhbrSink(hpoHw, hpoOut);
		const uint8_t sinkDsc = mode.dscEnabled ? 1u : 0u;
		(void)rdna4aux::dpcdWrite(hw.auxIo, hpoOut.aux, hpoOut.hpd, 0x0160u, &sinkDsc, 1u);

		const rdna4uhbr::TrainResult trRes = rdna4uhbr::trainUhbrLink(
		    hpoHw, hpoOut, dpcd, candRate, mode.dpLanes, hpoSe, hpoLe);
		if (trRes.status == rdna4uhbr::kTrainOk &&
		    rdna4uhbr::enableHpoStream(hpoHw, hpoSe, hpoLe) &&
		    rdna4uhbr::programUhbrPayload(hpoHw, hpoOut, hpoSe, hpoLe, pp, hblankSym)) {
			if (trainedRateOut) *trainedRateOut = candRate;
			return true;
		}
		rdna4uhbr::teardownHpoToDio(hpoHw, hpoOut, hpoSe, hpoLe,
		                            /*resetDpcdTo8b10b=*/!trRes.auxDead);
		if (!trRes.auxDead && mode.dscEnabled) {
			const uint8_t dscOff = 0u;
			(void)rdna4aux::dpcdWrite(hw.auxIo, hpoOut.aux, hpoOut.hpd, 0x0160u, &dscOff, 1u);
		}
		if (trRes.auxDead || !rdna4uhbr::detail::hpdConnected(hpoHw, hpoOut.hpd)) {
			if (auxDeadOut) *auxDeadOut = true;
			break;
		}
	}
	return false;
}

__attribute__((noinline))
inline bool compute_sec_dp_timing_regs(const rdna4edidmodes::DetailedTiming &timing,
                                       uint32_t dprefClkHz,
                                       const rdna4dml::GlobalSync *dmlGlobalSync,
                                       rdna4modeset::TimingRegs *trOut) {
	if (!trOut || !rdna4modeset::computeTimingRegs(timing, dprefClkHz, 0u, 0u, trOut)) {
		return false;
	}
	if (dmlGlobalSync && dmlGlobalSync->vstartupLines > 0u) {
		trOut->vStartup = dmlGlobalSync->vstartupLines & 0x3FFu;
		trOut->vUpdate = (dmlGlobalSync->vupdateOffsetPixels & 0xFFFFu) |
		                 ((dmlGlobalSync->vupdateWidthPixels & 0x3FFu) << 16);
		trOut->vReady = dmlGlobalSync->vreadyOffsetPixels & 0x3FFFu;
		const uint32_t vBlankStart = trOut->vBlankSE & 0x7FFFu;
		const uint32_t fp2 = (dmlGlobalSync->vstartupLines > trOut->vBlankEnd + 1u)
		                         ? (dmlGlobalSync->vstartupLines - (trOut->vBlankEnd + 1u))
		                         : 1u;
		trOut->vtgCtrl = (vBlankStart << 16) | (fp2 & 0x7FFFu);
		if (dmlGlobalSync->pstateKeepoutStartLines > 0u) {
			trOut->pstateReg = (trOut->pstateReg & ~0x7FFFu) | (dmlGlobalSync->pstateKeepoutStartLines & 0x7FFFu);
		}
	}
	return true;
}

__attribute__((noinline))
inline bool program_sec_dp_optc_otg_stage(const rdna4modeset::Hw &hw,
                                          const rdna4aux::DpcdCaps &dpcd,
                                          const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                          uint32_t dprefClkHz,
                                          const rdna4dml::GlobalSync *dmlGlobalSync,
                                          uint32_t otg,
                                          uint32_t priPipe,
                                          uint32_t partnerPipe,
                                          bool useOdm,
                                          uint8_t wireBpc,
                                          uint32_t dscSliceWidth,
                                          bool activeUseUhbr,
                                          bool *touchedPartnerOppOut,
                                          bool *touchedOppOut,
                                          bool *touchedVtgOut,
                                          bool *touchedOtgOut,
                                          rdna4hdmiauto::SecondaryDpFailStage *failStageOut,
                                          uint32_t msaOut[4]) {
	using namespace rdna4modeset;
	using rdna4hdmiauto::SecondaryDpFailStage;
	TimingRegs tr {};
	if (!compute_sec_dp_timing_regs(mode.timing, dprefClkHz, dmlGlobalSync, &tr)) {
		if (failStageOut) *failStageOut = SecondaryDpFailStage::TimingRegs;
		return false;
	}
	if (msaOut) {
		msaOut[0] = tr.msa1;
		msaOut[1] = tr.msa2;
		msaOut[2] = tr.msa3;
		msaOut[3] = tr.msa4;
	}
	auto rmw = [&](uint32_t seg, uint32_t off, uint32_t clr, uint32_t set) -> bool {
		const uint32_t cur = hw.rdSeg(hw.cookie, seg, off);
		if (cur == 0xffffffffu) return false;
		return hw.wrSeg(hw.cookie, seg, off, (cur & ~clr) | set);
	};
	const uint32_t ob = otg * kSeg2OtgStride;
	const uint32_t odmB = otg * kSeg2OdmStride;
	const uint32_t fb = priPipe * kSeg2FmtStride;
	const uint32_t oppReg = rdna4hdmiauto::kSeg2OppPipe0Control + otg * rdna4hdmiauto::kSeg2OppPipeStride;

	bool ok = rmw(2u, kSeg2OptcDataFmt + odmB, (3u << 4) | 3u, 0u);
	program_sec_dp_optc_dsc_stage(hw, otg, dpcd, mode, wireBpc, useOdm);
	if (useOdm && partnerPipe < 4u) {
		const ResizeIo rio { hw.cookie, hw.rdSeg, hw.wrSeg, hw.delayUs };
		const uint32_t segW = mode.timing.width / 2u;
		const uint32_t partnerOppReg = rdna4hdmiauto::kSeg2OppPipe0Control + partnerPipe * rdna4hdmiauto::kSeg2OppPipeStride;
		const uint32_t pfb = partnerPipe * kSeg2FmtStride;
		ok &= (segW > 0u && segW <= 0x1fffu);
		ok &= rmw(2u, partnerOppReg, 1u, 1u);
		if (touchedPartnerOppOut) *touchedPartnerOppOut = true;
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0BitDepthCntl + pfb, fmtBitDepthControl(wireBpc));
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0DynExpCntl + pfb, fmtDynamicExpControl(wireBpc));
		ok &= dpgSetDimensions(rio, priPipe, segW, mode.timing.height);
		ok &= dpgSetBlank(rio, priPipe, true);
		ok &= dpgSetDimensions(rio, partnerPipe, segW, mode.timing.height);
		ok &= dpgSetBlank(rio, partnerPipe, true);
		const uint32_t src2 = kOptcNumSeg2 |
		                      ((priPipe & 0xfu) << 16) |
		                      ((partnerPipe & 0xfu) << 20) |
		                      (kOptcSegSrcNone << 24) |
		                      (kOptcSegSrcNone << 28);
		const uint32_t mem2 = odmMemoryConfigMask(priPipe, partnerPipe, true, mode.timing.width);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2OptcMemCfg + odmB, mem2);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB, src2);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2OptcWidthCtrl + odmB,
		               optcWidthControlValue(segW, mode.dscEnabled, dscSliceWidth));
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + ob, 1u | tr.hTimingManualBit);
	} else {
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2OptcMemCfg + odmB, 0u);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB,
		               0xfff00000u | ((priPipe & 0xfu) << 16));
		if (mode.dscEnabled && mode.timing.width > 0u && mode.timing.width <= 0x1fffu) {
			ok &= hw.wrSeg(hw.cookie, 2u, kSeg2OptcWidthCtrl + odmB,
			               optcWidthControlValue(mode.timing.width, true, dscSliceWidth));
		}
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + ob, tr.hTimingManualBit);
	}

	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HTotal + ob, tr.hTotal);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HSyncA + ob, tr.hSyncA);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HBlankSE + ob, tr.hBlankSE);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HSyncACntl + ob, tr.hSyncACntl);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotal + ob, tr.vTotal);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob, tr.vTotalMin);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob, tr.vTotalMax);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VSyncA + ob, tr.vSyncA);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VBlankSE + ob, tr.vBlankSE);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VSyncACntl + ob, tr.vSyncACntl);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VStartup + ob, tr.vStartup);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VUpdate + ob, tr.vUpdate);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VReady + ob, tr.vReady);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0PstateReg + ob, tr.pstateReg);
	ok &= rmw(2u, oppReg, 0u, 1u);
	if (touchedOppOut) *touchedOppOut = true;
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Vtg0Control + otg, (tr.vtgCtrl & 0x7fff7fffu) | (1u << 31));
	if (touchedVtgOut) *touchedVtgOut = true;
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0BitDepthCntl + fb, fmtBitDepthControl(wireBpc));
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0DynExpCntl + fb, fmtDynamicExpControl(wireBpc));
	const uint32_t outMux = activeUseUhbr ? rdna4uhbr::kOtgOutMuxHpoDp : rdna4uhbr::kOtgOutMuxDio;
	ok &= rmw(2u, kSeg2Otg0Control + ob, 0x301u | (3u << 20), ((outMux & 3u) << 20) | (2u << 8) | 1u);
	if (touchedOtgOut) *touchedOtgOut = true;
	if (!ok) {
		if (failStageOut) *failStageOut = SecondaryDpFailStage::OtgProgram;
		return false;
	}

	uint32_t elapsed = 0u;
	for (;;) {
		const uint32_t oc = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
		if (oc == 0xffffffffu) break;
		if ((oc & (1u << 16)) != 0u) return true;
		if (elapsed >= 50000u) break;
		const uint32_t step = (elapsed < 1000u) ? 10u : 1000u;
		hw.delayUs(hw.cookie, step);
		elapsed += step;
	}
	if (failStageOut) *failStageOut = SecondaryDpFailStage::OtgMasterEnTimeout;
	return false;
}

__attribute__((noinline))
inline bool validate_and_extract_sec_dp_dto(const rdna4edidmodes::DetailedTiming &timing,
                                            uint32_t dprefClkHz,
                                            const rdna4dml::GlobalSync *dmlGlobalSync,
                                            uint32_t *dtoPhaseOut,
                                            uint32_t *dtoModuloOut,
                                            uint32_t *dtoIntOut) {
	rdna4modeset::TimingRegs tr {};
	if (!compute_sec_dp_timing_regs(timing, dprefClkHz, dmlGlobalSync, &tr)) return false;
	if (dtoPhaseOut) *dtoPhaseOut = tr.dtoPhase;
	if (dtoModuloOut) *dtoModuloOut = tr.dtoModulo;
	if (dtoIntOut) *dtoIntOut = tr.dtoInt;
	return true;
}

} // namespace detail

// Bring up a secondary DisplayPort link (DIO 8b/10b or HPO 128b/132b UHBR, uncompressed or
// DSC 1.2a, single-pipe or detached-plane 2:1 ODM combine) with fail-closed rollback.
__attribute__((noinline))
inline bool bringup_secondary_dp_link_ex(const rdna4modeset::Hw &source,
                                         const rdna4hdmiauto::SecondaryRoute &sec,
                                         const rdna4aux::DpcdCaps &rawDpcd,
                                         const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                         uint32_t dprefClkHz = rdna4hdmiauto::kDefaultDprefClkHz,
                                         uint8_t *trainedRateOut = nullptr,
                                         rdna4hdmiauto::SecondaryDpBringupDiag *diagOut = nullptr,
                                         const rdna4dml::GlobalSync *dmlGlobalSync = nullptr,
                                         const SecDpBringupOptions *opts = nullptr) {
	using namespace rdna4modeset;
	using rdna4hdmiauto::SecondaryDpFailStage;
	rdna4cold::Fault localFault {};
	rdna4cold::Guard<Hw> guard { source, diagOut ? diagOut->fault : localFault };
	const auto hw = rdna4hdmiauto::guarded_dp_hw(guard);
	if (diagOut) {
		*diagOut = rdna4hdmiauto::SecondaryDpBringupDiag {};
		diagOut->dprefClkHz = dprefClkHz;
	}
	if (!hw.rdSeg || !hw.wrSeg || !hw.phyControl || !hw.delayUs ||
	    !rdna4hdmiauto::route_valid(sec) || !sec.isDp || !mode.ok || !mode.isDp ||
	    !valid_sec_dp_rate_code(mode.dpLinkRate) ||
	    mode.dpLanes == 0u || mode.dpLanes > 4u || dprefClkHz == 0u) {
		if (diagOut) diagOut->stage = SecondaryDpFailStage::InvalidArgs;
		return false;
	}

	const rdna4aux::DpcdCaps dpcd = apply_board_cap_to_dpcd(rawDpcd, sec.maxLinkRateMbps);
	const uint32_t otg = sec.otg;
	const uint32_t dig = sec.dig;
	const uint32_t link = sec.link;
	const uint32_t priPipe = (opts && opts->primaryPipe < 4u) ? opts->primaryPipe : otg;
	const bool useOdm = opts && opts->odmCombine;
	const uint32_t partnerPipe = (useOdm && opts && opts->partnerPipe < 4u && opts->partnerPipe != priPipe)
	                                 ? opts->partnerPipe
	                                 : kNoPartnerPipe;
	if (useOdm && (partnerPipe >= 4u || !h_timing_divisible_by_2(mode.timing))) {
		if (diagOut) diagOut->stage = SecondaryDpFailStage::InvalidArgs;
		return false;
	}

	const bool startUhbr = rdna4aux::isUhbrRateCode(mode.dpLinkRate);
	uint32_t hpoSe = otg & 3u;
	uint32_t hpoLe = link & 3u;
	if (startUhbr) {
		const HpoEncoderExclusion excl = opts ? opts->hpoExclusion : HpoEncoderExclusion {};
		if (!resolve_secondary_hpo_encoders(otg, link, excl, &hpoSe, &hpoLe)) {
			if (diagOut) diagOut->stage = SecondaryDpFailStage::InvalidArgs;
			return false;
		}
	}

	const uint8_t wireBpc = (mode.bpc == 10u || mode.bpc == 12u) ? mode.bpc : 8u;
	uint32_t dscSliceWidth = 0u;
	if (mode.dscEnabled && !detail::validate_sec_dp_dsc_slice_width(dpcd, mode, wireBpc, useOdm, &dscSliceWidth)) {
		if (diagOut) diagOut->stage = SecondaryDpFailStage::InvalidArgs;
		return false;
	}

	uint32_t dtoPhase = 0u, dtoModulo = 0u, dtoInt = 0u;
	if (!detail::validate_and_extract_sec_dp_dto(
	        mode.timing, dprefClkHz, dmlGlobalSync, &dtoPhase, &dtoModulo, &dtoInt)) {
		if (diagOut) diagOut->stage = SecondaryDpFailStage::TimingRegs;
		return false;
	}

	const uint32_t ob = otg * kSeg2OtgStride;
	const uint32_t odmB = otg * kSeg2OdmStride;
	const uint32_t db = dig * kSeg2DigStride;
	const uint32_t be = link * kSeg2DigStride;
	const uint32_t oppReg = rdna4hdmiauto::kSeg2OppPipe0Control + otg * rdna4hdmiauto::kSeg2OppPipeStride;
	const uint32_t pgStatReg = rdna4hdmiauto::kSeg2Domain0PgStatus + otg * 2u;
	const uint32_t divShift = 1u + otg * 5u;
	const uint32_t divMask = 0x0fu << divShift;
	const uint32_t dtbShift = 3u * otg;
	const uint32_t dtbEnBit = 1u << (dtbShift + 2u);

	auto rmw = [&](uint32_t seg, uint32_t off, uint32_t clr, uint32_t set) -> bool {
		const uint32_t cur = hw.rdSeg(hw.cookie, seg, off);
		if (cur == 0xffffffffu) return false;
		return hw.wrSeg(hw.cookie, seg, off, (cur & ~clr) | set);
	};

	const rdna4aux::ActiveOutput dioOut = make_secondary_dp_output(sec, false);
	const rdna4aux::ActiveOutput hpoOut = make_secondary_dp_output(sec, true, hpoSe, hpoLe);
	const rdna4uhbr::HpoHw hpoHw = makeHpoHw(hw);

	uint8_t trainedRate = mode.dpLinkRate;
	bool activeUseUhbr = startUhbr;
	rdna4cold::DioClocks dio {};
	bool dioInited = false;
	bool touchedDioPhy = false;
	bool hpoLive = false;
	bool touchedDigFe = false;
	bool touchedDccg = false;
	uint32_t addedGate3Mask = 0u;
	uint32_t addedGate5Bit = 0u;
	bool touchedDto = false;
	uint32_t origPixRateDiv = 0u;
	bool touchedDsc = false;
	bool touchedOptcClk = false;
	bool touchedOtgClk = false;
	bool touchedOpp = false;
	bool touchedPartnerOpp = false;
	bool touchedOtg = false;
	bool touchedVtg = false;
	bool touchedSteer = false;
	bool touchedDigFifo = false;
	bool touchedVidStream = false;

	auto captureDiag = [&](SecondaryDpFailStage st) {
		if (!diagOut) return;
		diagOut->stage = st;
		diagOut->dprefClkHz = dprefClkHz;
		diagOut->hpoSe = activeUseUhbr ? hpoSe : 0xFFFFFFFFu;
		diagOut->hpoLe = activeUseUhbr ? hpoLe : 0xFFFFFFFFu;
		if (guard.fault.lost) return;
		if (touchedOtg && (touchedDigFe || hpoLive)) {
			diagOut->domainPgStatus = hw.rdSeg(hw.cookie, 2u, pgStatReg);
			diagOut->dtbclkPCntl = hw.rdSeg(hw.cookie, 1u, rdna4hdmiauto::kSeg1DtbclkPCntl);
			diagOut->optcInClkCtrl = hw.rdSeg(hw.cookie, 2u, kSeg2OptcInClkCtrl + odmB);
			diagOut->otgClkCtrl = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob);
			diagOut->otgControl = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
			if (touchedDigFe) {
				diagOut->digBeCntl = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0BeCntl + be);
				diagOut->digFifoCtrl0 = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db);
				diagOut->dpVidStreamCntl = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
			}
		}
		if ((st == SecondaryDpFailStage::LinkTrain ||
		     st == SecondaryDpFailStage::DigFifoResetTimeout ||
		     st == SecondaryDpFailStage::VidStreamUnblankTimeout) &&
		    !guard.fault.lost && hw.auxIo.read && dioOut.auxValid) {
			uint8_t laneSt[3] {};
			if (rdna4aux::dpcdRead(hw.auxIo, dioOut.aux, dioOut.hpd, 0x0202u, laneSt, 3u)) {
				diagOut->dpcdLane01Status = laneSt[0];
				diagOut->dpcdLane23Status = laneSt[1];
				diagOut->dpcdLaneAlignStatus = laneSt[2];
				diagOut->dpcdStatusValid = true;
			}
		}
	};

	auto failCleanup = [&](SecondaryDpFailStage st) __attribute__((noinline)) -> bool {
		captureDiag(st);
		if (guard.fault.lost) return false;

		if (hpoLive) {
			if (touchedDsc) {
				(void)rdna4uhbr::configureHpoDscPps(hpoHw, hpoSe, false, nullptr, true);
			}
			(void)rdna4uhbr::blankHpoStream(hpoHw, hpoSe);
		} else {
			if (touchedVidStream) (void)rmw(2u, kSeg2Dp0VidStreamCntl + db, 1u, 0u);
			if (touchedDigFifo) (void)rmw(2u, kSeg2Dig0FifoCtrl0 + db, 3u, 0u);
			if (touchedSteer) (void)rmw(2u, kSeg2Dp0SteerFifo + db, 3u, 0u);
		}
		if (touchedOtg) {
			(void)rmw(2u, kSeg2Otg0Control + ob, 0x301u, 2u << 8);
			uint32_t elapsed = 0u;
			for (;;) {
				const uint32_t oc = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
				if (oc == 0xffffffffu || (oc & 0x10001u) == 0u) break;
				if (elapsed >= 35000u) break;
				const uint32_t step = (elapsed < 1000u) ? 100u : 1000u;
				hw.delayUs(hw.cookie, step);
				elapsed += step;
			}
		}
		if (touchedDsc) {
			if (touchedOptcClk) configureOptcDsc(hw, otg, false, nullptr, false);
			const rdna4aux::ActiveOutput curOut = hpoLive ? hpoOut : dioOut;
			(void)configureDscHardware(hw, curOut, false, nullptr, partnerPipe, priPipe);
		}
		if (touchedPartnerOpp && partnerPipe < 4u) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + ob, 0u);
			(void)rmw(2u, kSeg2OppPipe0Control + partnerPipe * kSeg2OppPipeStride, 1u, 0u);
		}
		if (hpoLive) {
			rdna4uhbr::teardownHpoToDio(hpoHw, hpoOut, hpoSe, hpoLe, /*resetDpcdTo8b10b=*/true);
			hpoLive = false;
		}
		if (touchedVtg) (void)rmw(2u, kSeg2Vtg0Control + otg, 1u << 31, 0u);
		if (touchedOpp) (void)rmw(2u, oppReg, 1u, 0u);
		if (touchedOtgClk) (void)rmw(2u, kSeg2Otg0ClkCtrl + ob, 3u, 0u);
		if (touchedOptcClk) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB, 0xffff0000u);
			(void)rmw(2u, kSeg2OptcInClkCtrl + odmB, 3u, 0u);
		}
		if (touchedDto) {
			(void)rmw(1u, kSeg1Otg0PixRateCntl + otg * 4u, 0x1090u, 0u);
			(void)rmw(1u, kSeg1OtgPixRateDiv, divMask, origPixRateDiv & divMask);
			(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Phase + otg * 4u, 0u);
			(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Modulo + otg * 4u, 0u);
		}
		if (touchedDccg) {
			(void)rmw(1u, rdna4hdmiauto::kSeg1DtbclkPCntl, dtbEnBit, 0u);
			if (addedGate5Bit != 0u) (void)rmw(1u, rdna4hdmiauto::kSeg1DccgGateDisable5, addedGate5Bit, 0u);
			if (addedGate3Mask != 0u) (void)rmw(2u, rdna4hdmiauto::kSeg2DccgGateDisable3, addedGate3Mask, 0u);
		}
		if (touchedDigFe) {
			(void)rmw(2u, kSeg2Dig0FeEnCntl + db, 1u, 0u);
			(void)rmw(2u, kSeg2Dig0FeClkCntl + db, 0x10u, 0u);
			(void)rmw(2u, kSeg2Dig0StreamMap + dig, 0x7u, 0u);
		}
		if (dioInited) {
			dio.restore(hw, link, dig);
		}
		if (touchedDioPhy) {
			(void)hw.phyControl(hw.cookie, 2u, trainedRate, mode.dpLanes, 0u, 0u);
		}
		return false;
	};

	const uint32_t pipePclkKhz = useOdm ? ((mode.pixelClockKhz + 1u) / 2u) : mode.pixelClockKhz;
	if (hw.raiseClocks) {
		const uint32_t needDispKhz = static_cast<uint32_t>(
		    (static_cast<uint64_t>(pipePclkKhz) * 105ULL + 99ULL) / 100ULL);
		const uint32_t needDppKhz = static_cast<uint32_t>(
		    (static_cast<uint64_t>(pipePclkKhz) * 103ULL + 99ULL) / 100ULL);
		if (!hw.raiseClocks(hw.cookie, needDispKhz, needDppKhz)) {
			return failCleanup(SecondaryDpFailStage::RaiseClocks);
		}
	}

	uint32_t pgStatus = 0u;
	if (!rdna4cold::power_plane(hw, otg, pgStatus)) {
		if (diagOut) diagOut->domainPgStatus = pgStatus;
		return failCleanup(SecondaryDpFailStage::PowerDomainUngate);
	}
	if (priPipe != otg && !rdna4cold::power_plane(hw, priPipe, pgStatus)) {
		if (diagOut) diagOut->domainPgStatus = pgStatus;
		return failCleanup(SecondaryDpFailStage::PowerDomainUngate);
	}
	if (useOdm && partnerPipe < 4u && !rdna4cold::power_plane(hw, partnerPipe, pgStatus)) {
		if (diagOut) diagOut->domainPgStatus = pgStatus;
		return failCleanup(SecondaryDpFailStage::PowerDomainUngate);
	}

	auto enableDccgForOtg = [&]() -> bool {
		if (touchedDccg) return true;
		const uint32_t gate5Before = hw.rdSeg(hw.cookie, 1u, rdna4hdmiauto::kSeg1DccgGateDisable5);
		const uint32_t dtbBefore = hw.rdSeg(hw.cookie, 1u, rdna4hdmiauto::kSeg1DtbclkPCntl);
		if (gate5Before == 0xffffffffu || dtbBefore == 0xffffffffu) {
			return false;
		}
		const uint32_t gate5Bit = 1u << otg;
		addedGate5Bit = (~gate5Before) & gate5Bit;
		const uint32_t nextDtb = (dtbBefore & ~(0x3u << dtbShift)) | dtbEnBit;

		bool ok = true;
		// SYMCLK32_SE/LE bits in DCCG_GATE_DISABLE_CNTL3 belong strictly to DP 128b/132b HPO;
		// never touch them on 8b/10b DIO or index LE by otg (which can collide with primary HPO).
		if (activeUseUhbr) {
			const uint32_t gate3Before = hw.rdSeg(hw.cookie, 2u, rdna4hdmiauto::kSeg2DccgGateDisable3);
			if (gate3Before == 0xffffffffu) return false;
			const uint32_t gate3Mask = rdna4hdmiauto::dccg_gate_disable3_hpo_mask(hpoSe, hpoLe);
			addedGate3Mask = (~gate3Before) & gate3Mask;
			ok &= hw.wrSeg(hw.cookie, 2u, rdna4hdmiauto::kSeg2DccgGateDisable3, gate3Before | gate3Mask);
		}
		ok &= hw.wrSeg(hw.cookie, 1u, rdna4hdmiauto::kSeg1DccgGateDisable5, gate5Before | gate5Bit);
		ok &= hw.wrSeg(hw.cookie, 1u, rdna4hdmiauto::kSeg1DtbclkPCntl, nextDtb);
		touchedDccg = true;
		return ok;
	};

	auto stopReusedOtgIfActive = [&]() {
		const uint32_t preOtgClk = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob);
		if (preOtgClk != 0xffffffffu && (preOtgClk & (1u << 8)) != 0u) {
			const uint32_t preOtgCtrl = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
			if (preOtgCtrl != 0xffffffffu && (preOtgCtrl & rdna4det::kOtgActiveMask) != 0u) {
				(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB, 0xffff0000u);
				(void)rmw(2u, kSeg2Otg0Control + ob, 0x301u, 2u << 8);
				(void)rmw(2u, kSeg2Vtg0Control + otg, 1u << 31, 0u);
				uint32_t stopElapsed = 0u;
				for (;;) {
					const uint32_t oc = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
					if (oc == 0xffffffffu || (oc & (1u << 16)) == 0u) break;
					if (stopElapsed >= 50000u) break;
					const uint32_t step = (stopElapsed < 1000u) ? 10u : 1000u;
					hw.delayUs(hw.cookie, step);
					stopElapsed += step;
				}
				(void)rmw(2u, kSeg2Otg0Control + ob, 3u << 20, 0u);
				(void)rmw(2u, kSeg2Otg0ClkCtrl + ob, 3u, 0u);
				(void)rmw(2u, kSeg2OptcInClkCtrl + odmB, 3u, 0u);
			}
		}
	};

	auto trainDio = [&](uint8_t startRate8b) __attribute__((noinline)) -> bool {
		if (!dioInited) {
			if (!dio.enable(hw, link, dig, sec.hpd, rdna4dpms::kDigModeDp)) {
				return failCleanup(SecondaryDpFailStage::DigBeInit);
			}
			dioInited = true;
		}
		if (hw.dmubSubmit) {
			rdna4dpms::DmubCmd encCmd {};
			rdna4dpms::build_dmub_encoder_control(&encCmd,
			                                      static_cast<uint8_t>(dig),
			                                      rdna4dpms::kAtomEncStreamSetup,
			                                      static_cast<uint8_t>(rdna4dpms::kDigModeDp),
			                                      mode.dpLanes,
			                                      mode.pixelClockKhz,
			                                      /*bitPerColor=*/0u,
			                                      /*dpLinkRate270Mhz=*/startRate8b);
			if (!hw.dmubSubmit(hw.cookie, encCmd.dw)) {
				return failCleanup(SecondaryDpFailStage::DmubEncoderSetup);
			}
		}
		const bool enableFec = mode.dscEnabled && ((dpcd.fecCap & 1u) != 0u);
		if (mode.dscEnabled && !enableFec) {
			return failCleanup(SecondaryDpFailStage::LinkTrain);
		}
		const uint64_t reqKbps = mode.dscEnabled
		                             ? ((mode.timing.pixelClockHz * static_cast<uint64_t>(mode.dscBppX16) + 15999ULL) / 16000ULL)
		                             : rdna4aux::requiredRgbKbps(mode.timing.pixelClockHz, wireBpc);
		const uint64_t marginNum = mode.dscEnabled ? 102ULL : 1003ULL;
		const uint64_t marginDen = 1000ULL;
		const uint64_t effMarginDen = mode.dscEnabled ? 100ULL : marginDen;

		touchedDioPhy = true;
		trainedRate = startRate8b;
		if (!trainDpLinkWithFallback(hw, dioOut, dpcd, startRate8b, mode.dpLanes,
		                             enableFec, reqKbps, marginNum, effMarginDen, &trainedRate)) {
			return failCleanup(SecondaryDpFailStage::LinkTrain);
		}
		if (hw.dmubSubmit && trainedRate != startRate8b) {
			rdna4dpms::DmubCmd encCmd {};
			rdna4dpms::build_dmub_encoder_control(&encCmd,
			                                      static_cast<uint8_t>(dig),
			                                      rdna4dpms::kAtomEncStreamSetup,
			                                      static_cast<uint8_t>(rdna4dpms::kDigModeDp),
			                                      mode.dpLanes,
			                                      mode.pixelClockKhz,
			                                      /*bitPerColor=*/0u,
			                                      /*dpLinkRate270Mhz=*/trainedRate);
			if (!hw.dmubSubmit(hw.cookie, encCmd.dw)) {
				return failCleanup(SecondaryDpFailStage::DmubEncoderSetup);
			}
		}
		bool bindOk = true;
		if (!dio.enable_symclk(hw, link, dig) ||
		    !dio.bind(hw, link, dig, sec.hpd, rdna4dpms::kDigModeDp)) {
			return failCleanup(SecondaryDpFailStage::DigFeBind);
		}
		bindOk &= rmw(2u, kSeg2Dig0FeClkCntl + db, 0x17u, 0x10u);
		bindOk &= rmw(2u, kSeg2Dig0FeEnCntl + db, 0u, 1u);
		bindOk &= rmw(2u, kSeg2Dig0StreamMap + dig, 0x7u, link & 0x7u);
		bindOk &= rmw(2u, kSeg2Dig0FeCntl + db, 0x7u, otg & 0x7u);
		touchedDigFe = true;
		if (!bindOk) {
			return failCleanup(SecondaryDpFailStage::DigFeBind);
		}
		if (!enableDccgForOtg()) {
			return failCleanup(SecondaryDpFailStage::DccgClockEnable);
		}
		stopReusedOtgIfActive();
		activeUseUhbr = false;
		return true;
	};

	if (startUhbr) {
		// DPSTREAMCLK{se} selects DTBCLK_P{otg}, so DTBCLK_P{otg} must run before HPO stream clocks start.
		if (!enableDccgForOtg()) {
			return failCleanup(SecondaryDpFailStage::DccgClockEnable);
		}
		stopReusedOtgIfActive();

		bool auxDead = false;
		if (detail::train_sec_dp_uhbr_stage(
		        hw, hpoHw, hpoOut, dpcd, mode, wireBpc, hpoSe, hpoLe, &trainedRate, &auxDead)) {
			hpoLive = true;
			activeUseUhbr = true;
		} else {
			const bool canFallbackDio = !auxDead && (!opts || opts->allowUhbrFallbackToDio);
			const uint8_t max8b = effectiveMax8b10bRate(dpcd);
			const bool fecOk = !mode.dscEnabled || ((dpcd.fecCap & 1u) != 0u);
			const uint64_t reqKbps = mode.dscEnabled
			                             ? ((mode.timing.pixelClockHz * static_cast<uint64_t>(mode.dscBppX16) + 15999ULL) / 16000ULL)
			                             : rdna4aux::requiredRgbKbps(mode.timing.pixelClockHz, wireBpc);
			const bool fits8b = canFallbackDio && fecOk && max8b >= 0x06u &&
			                    linkFitsBandwidth(max8b, mode.dpLanes, reqKbps,
			                                      mode.dscEnabled ? 102ULL : 1003ULL,
			                                      mode.dscEnabled ? 100ULL : 1000ULL,
			                                      mode.dscEnabled);
			if (!fits8b) {
				return failCleanup(SecondaryDpFailStage::LinkTrain);
			}
			if (!trainDio(max8b)) return false;
		}
	} else {
		if (!trainDio(mode.dpLinkRate)) return false;
	}

	if (trainedRateOut) *trainedRateOut = trainedRate;
	const rdna4aux::ActiveOutput targetOut = activeUseUhbr ? hpoOut : dioOut;

	if (mode.dscEnabled) {
		touchedDsc = true;
		if (!detail::program_sec_dp_dsc_hw_stage(hw, targetOut, dpcd, mode, wireBpc, useOdm, partnerPipe, priPipe)) {
			return failCleanup(SecondaryDpFailStage::DpMsaProgram);
		}
	}

	{
		origPixRateDiv = hw.rdSeg(hw.cookie, 1u, kSeg1OtgPixRateDiv);
		if (origPixRateDiv == 0xffffffffu) {
			return failCleanup(SecondaryDpFailStage::DpDtoProgram);
		}
		bool ok = true;
		ok &= hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Phase + otg * 4u, dtoPhase);
		ok &= hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Modulo + otg * 4u, dtoModulo);
		ok &= rmw(1u, kSeg1OtgPixRateDiv, divMask, (dtoInt << divShift) & divMask);
		ok &= rmw(1u, kSeg1Otg0PixRateCntl + otg * 4u, 0x1093u, 0x1090u);
		touchedDto = true;
		if (!ok) {
			return failCleanup(SecondaryDpFailStage::DpDtoProgram);
		}
		bool dpDtoOn = false;
		for (uint32_t i = 0u; i < 50u; ++i) {
			const uint32_t pr = hw.rdSeg(hw.cookie, 1u, kSeg1Otg0PixRateCntl + otg * 4u);
			if (pr == 0xffffffffu) break;
			if ((pr & 0x90u) == 0x90u) {
				dpDtoOn = true;
				break;
			}
			hw.delayUs(hw.cookie, 100u);
		}
		if (!dpDtoOn) {
			return failCleanup(SecondaryDpFailStage::DpDtoProgram);
		}
	}

	{
		if (!rmw(2u, kSeg2OptcInClkCtrl + odmB, 0u, 3u)) {
			return failCleanup(SecondaryDpFailStage::OptcInputClkOn);
		}
		touchedOptcClk = true;
		bool optcClkOn = false;
		for (uint32_t i = 0u; i < 200u; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2OptcInClkCtrl + odmB);
			if (r == 0xffffffffu) break;
			if ((r & 4u) != 0u) {
				optcClkOn = true;
				break;
			}
			hw.delayUs(hw.cookie, 10u);
		}
		if (!optcClkOn) {
			return failCleanup(SecondaryDpFailStage::OptcInputClkOn);
		}

		if (!rmw(2u, kSeg2Otg0ClkCtrl + ob, 0u, 3u)) {
			return failCleanup(SecondaryDpFailStage::OtgClkOn);
		}
		touchedOtgClk = true;
		bool otgClkOn = false;
		for (uint32_t i = 0u; i < 200u; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob);
			if (r == 0xffffffffu) break;
			if ((r & (1u << 8)) != 0u) {
				otgClkOn = true;
				break;
			}
			hw.delayUs(hw.cookie, 10u);
		}
		if (!otgClkOn) {
			return failCleanup(SecondaryDpFailStage::OtgClkOn);
		}
	}

	uint32_t msa[4] {};
	{
		SecondaryDpFailStage otgFailStage = SecondaryDpFailStage::OtgProgram;
		if (!detail::program_sec_dp_optc_otg_stage(
		        hw, dpcd, mode, dprefClkHz, dmlGlobalSync, otg, priPipe, partnerPipe,
		        useOdm, wireBpc, dscSliceWidth, activeUseUhbr,
		        &touchedPartnerOpp, &touchedOpp, &touchedVtg, &touchedOtg,
		        &otgFailStage, msa)) {
			return failCleanup(otgFailStage);
		}
	}

	if (activeUseUhbr) {
		if (!rdna4uhbr::programHpoStreamMsa(hpoHw, hpoSe, mode.timing, wireBpc, mode.dscEnabled, false, false)) {
			return failCleanup(SecondaryDpFailStage::DpMsaProgram);
		}
		if (!rdna4uhbr::unblankHpoStream(hpoHw, hpoSe, otg)) {
			return failCleanup(SecondaryDpFailStage::VidStreamUnblankTimeout);
		}
		captureDiag(SecondaryDpFailStage::None);
		return !guard.fault.lost;
	}

	const uint32_t pixPerCycle = (mode.timing.pixelClockHz > 4ULL * dprefClkHz) ? 3u
	                           : (mode.timing.pixelClockHz > 2ULL * dprefClkHz) ? 2u
	                           : (mode.timing.pixelClockHz > dprefClkHz)        ? 1u
	                                                                            : 0u;
	const uint32_t symClkKhz = rdna4aux::linkCodeToRateKbps(trainedRate) / 10u;
	const uint32_t pixClkKhz = mode.pixelClockKhz;
	if (!symClkKhz || !pixClkKhz) {
		return failCleanup(SecondaryDpFailStage::DpMsaProgram);
	}
	const uint32_t mVid = static_cast<uint32_t>((0x8000ULL * pixClkKhz) / symClkKhz);

	const uint32_t prevPf = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0PixelFormat + db);
	const uint32_t prevCol = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaColorim + db);
	if (prevPf == 0xffffffffu || prevCol == 0xffffffffu) {
		return failCleanup(SecondaryDpFailStage::DpMsaProgram);
	}

	{
		bool ok = true;
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam1 + db, msa[0]);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam2 + db, msa[1]);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam3 + db, msa[2]);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam4 + db, msa[3]);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0PixelFormat + db,
		               dpPixelFormatValue(prevPf, wireBpc, mode.dscEnabled));
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaColorim + db, dpMsaColorimetryValue(prevCol, wireBpc));
		ok &= rmw(2u, kSeg2Dp0VidTiming + db, 1u << 8, 0u);
		ok &= rmw(2u, kSeg2Dp0VidN + db, 0xffffffu, 0x8000u);
		ok &= rmw(2u, kSeg2Dp0VidM + db, 0xffffffu, mVid & 0xffffffu);
		ok &= rmw(2u, kSeg2Dp0VidTiming + db, 0x0000c000u, ((pixPerCycle & 3u) << 14) | (1u << 8));
		if (!ok) {
			return failCleanup(SecondaryDpFailStage::DpMsaProgram);
		}
	}

	{
		bool ok = true;
		ok &= rmw(2u, kSeg2Dp0SteerFifo + db, 0x74u, 2u);
		touchedSteer = true;
		hw.delayUs(hw.cookie, 10u);
		ok &= rmw(2u, kSeg2Dp0SteerFifo + db, 2u, 1u);
		if (!ok) {
			return failCleanup(SecondaryDpFailStage::SteerFifoReset);
		}
	}

	if (!rmw(2u, kSeg2Dp0VidStreamCntl + db, 0x301u, 0x201u)) {
		return failCleanup(SecondaryDpFailStage::VidStreamUnblankTimeout);
	}
	touchedVidStream = true;
	hw.delayUs(hw.cookie, 100u);

	const uint32_t dfBase = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db);
	if (dfBase == 0xffffffffu) {
		return failCleanup(SecondaryDpFailStage::DigFifoResetTimeout);
	}
	const uint32_t df = (dfBase & ~0x3010037fu) | (7u << 2) | ((pixPerCycle & 3u) << 8);
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db, df | 2u)) {
		return failCleanup(SecondaryDpFailStage::DigFifoResetTimeout);
	}
	touchedDigFifo = true;
	bool resetDoneSet = false;
	for (uint32_t i = 0u; i < 200u; ++i) {
		const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db);
		if (r == 0xffffffffu) break;
		if ((r & (1u << 20)) != 0u) {
			resetDoneSet = true;
			break;
		}
		hw.delayUs(hw.cookie, 10u);
	}
	if (!resetDoneSet || !hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db, df & ~2u)) {
		return failCleanup(SecondaryDpFailStage::DigFifoResetTimeout);
	}
	bool resetDoneClr = false;
	for (uint32_t i = 0u; i < 200u; ++i) {
		const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db);
		if (r == 0xffffffffu) break;
		if ((r & (1u << 20)) == 0u) {
			resetDoneClr = true;
			break;
		}
		hw.delayUs(hw.cookie, 10u);
	}
	if (!resetDoneSet || !resetDoneClr ||
	    !hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db, (df & ~2u) | 1u)) {
		return failCleanup(SecondaryDpFailStage::DigFifoResetTimeout);
	}
	hw.delayUs(hw.cookie, 100u);

	if (!rmw(2u, kSeg2Dp0VidStreamCntl + db, 0u, 1u)) {
		return failCleanup(SecondaryDpFailStage::VidStreamUnblankTimeout);
	}
	uint32_t unblankElapsed = 0u;
	for (;;) {
		const uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
		if (v == 0xffffffffu) break;
		if ((v & 0x10001u) == 0x10001u) {
			captureDiag(SecondaryDpFailStage::None);
			return !guard.fault.lost;
		}
		if (guard.fault.lost || unblankElapsed >= 50000u) break;
		const uint32_t step = (unblankElapsed < 1000u) ? 100u : 1000u;
		hw.delayUs(hw.cookie, step);
		unblankElapsed += step;
	}
	return failCleanup(SecondaryDpFailStage::VidStreamUnblankTimeout);
}

// Tear down a secondary DP (DIO 8b/10b or HPO 128b/132b UHBR, active or DPMS-off, with
// optional DSC/ODM) or HDMI TMDS head without touching primaryOtg or shared HPO_TOP gates.
__attribute__((noinline))
inline bool disable_secondary_dp_or_tmds_hw(const rdna4modeset::Hw &source,
                                            const rdna4hdmiauto::SecondaryRoute &sec,
                                            uint32_t primaryOtg,
                                            uint8_t dpRateCode = 0x06u,
                                            uint8_t dpLanes = 4u,
                                            bool dscEnabled = false,
                                            uint32_t dscPriPipe = 0xFFFFFFFFu,
                                            uint32_t dscPartnerPipe = 0xFFFFFFFFu,
                                            uint32_t hpoSeOverride = 0xFFFFFFFFu,
                                            uint32_t hpoLeOverride = 0xFFFFFFFFu) {
	using namespace rdna4modeset;
	rdna4cold::Fault fault {};
	rdna4cold::Guard<Hw> guard { source, fault };
	const auto hw = rdna4hdmiauto::guarded_dp_hw(guard);
	if (!hw.rdSeg || !hw.wrSeg || !rdna4hdmiauto::route_valid(sec) || sec.otg == primaryOtg) {
		return false;
	}
	const uint32_t otg = sec.otg;
	const uint32_t dig = sec.dig;
	const uint32_t link = sec.link;
	const uint32_t ob = otg * kSeg2OtgStride;
	const uint32_t odmB = otg * kSeg2OdmStride;
	const uint32_t db = dig * kSeg2DigStride;
	const uint32_t be = link * kSeg2DigStride;
	const uint32_t oppReg = rdna4hdmiauto::kSeg2OppPipe0Control + otg * rdna4hdmiauto::kSeg2OppPipeStride;
	const uint32_t dtbShift = 3u * otg;
	const uint32_t dtbEnBit = 1u << (dtbShift + 2u);

	auto rmw = [&](uint32_t seg, uint32_t off, uint32_t clr, uint32_t set) {
		const uint32_t cur = hw.rdSeg(hw.cookie, seg, off);
		if (cur != 0xffffffffu) {
			(void)hw.wrSeg(hw.cookie, seg, off, (cur & ~clr) | set);
		}
	};

	const bool isHpoDp = sec.isDp && rdna4aux::isUhbrRateCode(dpRateCode);

	const uint32_t hpoSe = (hpoSeOverride < 4u) ? hpoSeOverride : (otg & 3u);
	const uint32_t hpoLe = (hpoLeOverride < 4u) ? hpoLeOverride : (link & 3u);
	const rdna4uhbr::HpoHw hpoHw = makeHpoHw(hw);
	const rdna4aux::ActiveOutput hpoOut = make_secondary_dp_output(sec, true, hpoSe, hpoLe);
	const rdna4aux::ActiveOutput dioOut = make_secondary_dp_output(sec, false);

	if (isHpoDp) {
		const uint32_t seClk = hw.rdSeg(hw.cookie, 2u,
		                                rdna4uhbr::kSeg2DpStreamEnc0ClkCntl + hpoSe * rdna4uhbr::kSeg2HpoStride);
		if (seClk != 0xffffffffu && (seClk & 1u) != 0u) {
			if (dscEnabled) {
				(void)rdna4uhbr::configureHpoDscPps(hpoHw, hpoSe, false, nullptr, true);
			}
			(void)rdna4uhbr::blankHpoStream(hpoHw, hpoSe);
			if (hpoOut.auxValid && rdna4uhbr::detail::hpdConnected(hpoHw, hpoOut.hpd)) {
				(void)hw.wrSeg(hw.cookie, 2u,
				               rdna4uhbr::kSeg2DpDphySym320VcRate0 + hpoLe * rdna4uhbr::kSeg2HpoStride + hpoSe,
				               0u);
				(void)rdna4uhbr::updateUhbrTimeSlots(hpoHw, hpoOut, hpoSe, hpoLe, 0u);
			}
			(void)rdna4uhbr::disableHpoStream(hpoHw, hpoSe);
		}
	} else if (sec.isDp) {
		rmw(2u, kSeg2Dp0VidStreamCntl + db, 1u, 0u);
		rmw(2u, kSeg2Dig0FifoCtrl0 + db, 3u, 0u);
		rmw(2u, kSeg2Dp0SteerFifo + db, 3u, 0u);
	} else {
		rmw(2u, kSeg2Dig0FifoCtrl0 + db, 3u, 0u);
	}

	rmw(2u, kSeg2Otg0Control + ob, 0x301u, 2u << 8);
	uint32_t elapsed = 0u;
	for (;;) {
		const uint32_t oc = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
		if (oc == 0xffffffffu || (oc & 0x10001u) == 0u) break;
		if (elapsed >= 35000u) break;
		const uint32_t step = (elapsed < 1000u) ? 100u : 1000u;
		if (hw.delayUs) hw.delayUs(hw.cookie, step);
		elapsed += step;
	}

	// Tear down DSC engines and 2:1 ODM partner state strictly AFTER OTG stops and BEFORE
	// OTG/OPTC clocks are gated off.
	const uint32_t priPipe = (dscPriPipe < 4u) ? dscPriPipe : otg;
	const bool hasPartner = (dscPartnerPipe < 4u && dscPartnerPipe != primaryOtg &&
	                         dscPartnerPipe != priPipe && dscPartnerPipe != otg);
	if (dscEnabled || hasPartner) {
		configureOptcDsc(hw, otg, false, nullptr, false);
		if (sec.isDp && dscEnabled) {
			if (!isHpoDp) {
				rmw(2u, kSeg2Dp0Gsp11Cntl + db, 1u << 4, 0u);
				rmw(2u, kSeg2Dp0SecCntl2 + db, 1u << 28, 0u);
				rmw(2u, kSeg2Dp0MsaVbidMisc + db, 0xffff8000u, 0u);
				rmw(2u, kSeg2Dp0DphyCntl + be, (1u << 4) | (1u << 5), 0u);
			}
			if (dioOut.auxValid && hw.auxIo.write && rdna4uhbr::detail::hpdConnected(hpoHw, dioOut.hpd)) {
				const uint8_t dscOff = 0u;
				(void)rdna4aux::dpcdWrite(hw.auxIo, dioOut.aux, dioOut.hpd, 0x0160u, &dscOff, 1u);
				if (!isHpoDp && (dpRateCode >= 0x06u)) {
					const uint8_t fecOff = 0u;
					(void)rdna4aux::dpcdWrite(hw.auxIo, dioOut.aux, dioOut.hpd, 0x0120u, &fecOff, 1u);
				}
			}
		}
		if (dscEnabled) {
			(void)configureSingleDscEngine(hw, priPipe, priPipe, false, nullptr, 0u);
			if (hasPartner) {
				(void)configureSingleDscEngine(hw, dscPartnerPipe, dscPartnerPipe, false, nullptr, 0u);
			}
		}
		if (hasPartner) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + ob, 0u);
			rmw(2u, rdna4hdmiauto::kSeg2OppPipe0Control + dscPartnerPipe * rdna4hdmiauto::kSeg2OppPipeStride, 1u, 0u);
		}
	}

	if (isHpoDp) {
		rdna4uhbr::teardownHpoToDio(hpoHw, hpoOut, hpoSe, hpoLe, /*resetDpcdTo8b10b=*/true);
	}

	rmw(2u, kSeg2Vtg0Control + otg, 1u << 31, 0u);
	rmw(2u, oppReg, 1u, 0u);
	rmw(2u, kSeg2Otg0ClkCtrl + ob, 3u, 0u);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB, 0xffff0000u);
	rmw(2u, kSeg2OptcInClkCtrl + odmB, 3u, 0u);
	rmw(1u, kSeg1Otg0PixRateCntl + otg * 4u, 0x1090u, 0u);
	(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Phase + otg * 4u, 0u);
	(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Modulo + otg * 4u, 0u);
	rmw(1u, rdna4hdmiauto::kSeg1DtbclkPCntl, dtbEnBit, 0u);
	if (isHpoDp) {
		rmw(2u, rdna4hdmiauto::kSeg2DccgGateDisable3,
		    rdna4hdmiauto::dccg_gate_disable3_hpo_mask(hpoSe, hpoLe), 0u);
	}
	rmw(1u, rdna4hdmiauto::kSeg1DccgGateDisable5, 1u << otg, 0u);

	if (isHpoDp) {
		const uint32_t feSym = hw.rdSeg(hw.cookie, 1u, kSeg1SymClkAClkEn + dig);
		const uint32_t beSym = hw.rdSeg(hw.cookie, 1u, kSeg1SymClkAClkEn + link);
		if (feSym != 0xffffffffu && (feSym & 0x10u) != 0u) {
			rmw(2u, kSeg2Dig0FeEnCntl + db, 1u, 0u);
			rmw(2u, kSeg2Dig0FeClkCntl + db, 0x10u, 0u);
			rmw(2u, kSeg2Dig0StreamMap + dig, 0x7u, 0u);
			rmw(1u, kSeg1SymClkAClkEn + dig, 0x710u, 0u);
		}
		if (beSym != 0xffffffffu && (beSym & 1u) != 0u) {
			rmw(2u, kSeg2Dig0BeCntl + be, 0x100u << dig, 0u);
			rmw(2u, kSeg2Dig0BeEnCntl + be, 1u, 0u);
			rmw(2u, kSeg2Dig0BeClkCntl + be, 0x10u, 0u);
			rmw(1u, kSeg1SymClkAClkEn + link, 1u, 0u);
		}
	} else {
		rmw(2u, kSeg2Dig0FeEnCntl + db, 1u, 0u);
		rmw(2u, kSeg2Dig0FeClkCntl + db, 0x10u, 0u);
		rmw(2u, kSeg2Dig0StreamMap + dig, 0x7u, 0u);
		rmw(2u, kSeg2Dig0BeCntl + be, 0x100u << dig, 0u);
		rmw(2u, kSeg2Dig0BeEnCntl + be, 1u, 0u);
		rmw(2u, kSeg2Dig0BeClkCntl + be, 0x10u, 0u);
		if (hw.phyControl) {
			const uint8_t lanes = (dpLanes >= 1u && dpLanes <= 4u) ? dpLanes : 4u;
			(void)hw.phyControl(hw.cookie, 2u, sec.isDp ? dpRateCode : 0u, lanes, 0u, 0u);
		}
		rmw(1u, kSeg1SymClkAClkEn + dig, 0x710u, 0u);
		rmw(1u, kSeg1SymClkAClkEn + link, 1u, 0u);
	}
	return !fault.lost;
}

// Wake a secondary DP link after DPMS D3 sleep while its HUBP/MPCC plane remains attached
// and blanked. Uncompressed links wake without stopping OTG; DSC links (whose sink DPCD 0x0160
// resets across D3->D0) or degraded wakes re-establish link + DSC + OPTC framing in place.
__attribute__((noinline))
inline bool wake_secondary_dp_link_hw(const rdna4modeset::Hw &hw,
                                      const rdna4ddcpad::DdcPadHw *padHw,
                                      const rdna4hdmiauto::SecondaryRoute &sec,
                                      const rdna4aux::DpcdCaps &rawDpcd,
                                      const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                      const rdna4dpms::DpSavedState &saved,
                                      uint32_t dprefClkHz,
                                      const SecDpBringupOptions *opts,
                                      uint8_t *trainedRateOut = nullptr) {
	if (!hw.rdSeg || !hw.wrSeg || !hw.phyControl || !hw.delayUs ||
	    !rdna4hdmiauto::route_valid(sec) || !sec.isDp || !mode.ok || !mode.isDp) {
		return false;
	}
	const uint8_t savedRate = (saved.valid && valid_sec_dp_rate_code(saved.linkRate))
	                              ? saved.linkRate
	                              : mode.dpLinkRate;
	const uint8_t savedLanes = (saved.valid && saved.laneCount >= 1u && saved.laneCount <= 4u)
	                               ? saved.laneCount
	                               : mode.dpLanes;
	const bool wantHpo = rdna4aux::isUhbrRateCode(savedRate);
	const uint32_t hpoSe = sec.otg & 3u;
	const uint32_t hpoLe = sec.link & 3u;
	const rdna4aux::ActiveOutput out = make_secondary_dp_output(sec, wantHpo, hpoSe, hpoLe);

	if (!mode.dscEnabled) {
		if (wantHpo) {
			(void)rdna4dpms::dpmsWakePrepare(hw, out, padHw);
			rdna4aux::DpcdCaps wakeDpcd {};
			if (rdna4aux::readDpcdCaps(hw.auxIo, out.aux, out.hpd, &wakeDpcd) == rdna4aux::kOk &&
			    wakeDpcd.valid) {
				wakeDpcd = apply_board_cap_to_dpcd(wakeDpcd, sec.maxLinkRateMbps);
				const rdna4uhbr::HpoHw hpoHw = rdna4modeset::makeHpoHw(hw);
				const uint8_t wireBpc = (mode.bpc == 10u || mode.bpc == 12u) ? mode.bpc : 8u;
				const uint64_t streamKbps = rdna4uhbr::uhbrStreamKbps(mode.timing, wireBpc, false, 0u, 0u);
				const rdna4uhbr::PayloadPlan pp =
				    saved.hpoPayload.valid
				        ? saved.hpoPayload
				        : rdna4uhbr::computeUhbrPayloadSlots(streamKbps, savedRate, savedLanes);
				const uint16_t hbSym =
				    (saved.hpoPayload.valid && saved.hpoHblankMinSym > 0u)
				        ? saved.hpoHblankMinSym
				        : rdna4uhbr::computeHblankMinSymbolWidth(mode.timing, streamKbps);
				if (pp.valid && rdna4aux::dpcdSupportsUhbrRate(wakeDpcd, savedRate) &&
				    rdna4uhbr::trainUhbrLink(hpoHw, out, wakeDpcd, savedRate, savedLanes, hpoSe, hpoLe).status ==
				        rdna4uhbr::kTrainOk &&
				    rdna4uhbr::enableHpoStream(hpoHw, hpoSe, hpoLe) &&
				    rdna4uhbr::programUhbrPayload(hpoHw, out, hpoSe, hpoLe, pp, hbSym) &&
				    rdna4uhbr::programHpoStreamMsa(hpoHw, hpoSe, mode.timing, wireBpc, false, false, false) &&
				    rdna4uhbr::unblankHpoStream(hpoHw, hpoSe, sec.otg) &&
				    rdna4dpms::detail::verify_optc_no_underflow(hw, sec.otg)) {
					if (trainedRateOut) *trainedRateOut = savedRate;
					return true;
				}
				rdna4uhbr::teardownHpoToDio(hpoHw, out, hpoSe, hpoLe, /*resetDpcdTo8b10b=*/true);
			}
		} else {
			const rdna4dpms::DpWakeResult wr = rdna4dpms::dpStreamWake(hw, out, padHw, saved);
			if (wr.ok) {
				if (trainedRateOut) *trainedRateOut = savedRate;
				return true;
			}
		}
	} else {
		(void)rdna4dpms::dpmsWakePrepare(hw, out, padHw);
	}

	rdna4hdmiauto::HdmiNegotiatedMode wakeMode = mode;
	wakeMode.dpLinkRate = savedRate;
	wakeMode.dpLanes = savedLanes;
	uint8_t newRate = savedRate;
	if (!bringup_secondary_dp_link_ex(hw, sec, rawDpcd, wakeMode, dprefClkHz,
	                                  &newRate, nullptr, nullptr, opts)) {
		return false;
	}
	if (trainedRateOut) *trainedRateOut = newRate;
	return true;
}

// Check DPCD 0x0202..0x0204 on an active secondary DP link (8b/10b or 128b/132b UHBR).
inline rdna4hdmiauto::SecondaryDpLinkCheck probe_secondary_dp_link_status_ex(
    const rdna4aux::Io &auxIo,
    uint32_t auxLine,
    uint32_t hpd,
    uint8_t activeLanes,
    bool isUhbr,
    uint8_t laneStOut[3] = nullptr) {
	uint8_t laneSt[3] {};
	if (activeLanes == 0u || activeLanes > 4u ||
	    !rdna4aux::dpcdRead(auxIo, auxLine, hpd, 0x0202u, laneSt, 3u)) {
		return rdna4hdmiauto::SecondaryDpLinkCheck::AuxError;
	}
	if (laneStOut) {
		laneStOut[0] = laneSt[0];
		laneStOut[1] = laneSt[1];
		laneStOut[2] = laneSt[2];
	}
	if (isUhbr) {
		if ((laneSt[2] & 0x10u) != 0u) return rdna4hdmiauto::SecondaryDpLinkCheck::LinkLost;
		if ((laneSt[2] & 0x0Cu) != 0x0Cu) return rdna4hdmiauto::SecondaryDpLinkCheck::LinkLost;
		for (uint8_t l = 0u; l < activeLanes; ++l) {
			const uint8_t nib = static_cast<uint8_t>((laneSt[l >> 1u] >> ((l & 1u) * 4u)) & 0x0Fu);
			if ((nib & 0x06u) != 0x06u) return rdna4hdmiauto::SecondaryDpLinkCheck::LinkLost;
		}
		return rdna4hdmiauto::SecondaryDpLinkCheck::Healthy;
	}
	if ((laneSt[2] & 0x01u) == 0u) return rdna4hdmiauto::SecondaryDpLinkCheck::LinkLost;
	for (uint8_t l = 0u; l < activeLanes; ++l) {
		const uint8_t nib = static_cast<uint8_t>((laneSt[l >> 1u] >> ((l & 1u) * 4u)) & 0x0Fu);
		if ((nib & 0x07u) != 0x07u) return rdna4hdmiauto::SecondaryDpLinkCheck::LinkLost;
	}
	return rdna4hdmiauto::SecondaryDpLinkCheck::Healthy;
}

} // namespace rdna4secdp

#endif // GARNET_DCN41_SEC_DP_PURE_H
#endif // GARNET_DCN41_SEC_DP_PURE_H
