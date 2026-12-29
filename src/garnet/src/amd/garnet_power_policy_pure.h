// garnet_power_policy_pure.h: GFX12 clock-gating bit transforms and
// power, DET0, UCLK, and GFXOFF boot-arg policy latches.
// Register offsets and masks verified against upstream Linux torvalds/linux:
//   drivers/gpu/drm/amd/include/asic_reg/gc/gc_12_0_0_offset.h
//   drivers/gpu/drm/amd/include/asic_reg/gc/gc_12_0_0_sh_mask.h
//   drivers/gpu/drm/amd/amdgpu/gfx_v12_0.c
#pragma once

#include <stdint.h>

namespace rdna4pwr {

// Boot-arg kill-switches / latches:
//   garnet-gfx-cg=0     disables GFX12 CGCG/CGLS/MGCG/FGCG (default ON)
//   garnet-det0=0       disables single-pipe DCN41 DET0 expansion (default ON)
//   garnet-uclk-pin=1   forces UCLK pinned at top DPM (default AUTO after DET0 expand)
//   garnet-gfxoff=0     kill-switch disabling GFXOFF guard/feature (default ON; =0 disables)
//   garnet-idle-clamp=1 opt-in Low GFXCLK clamp at boot (default OFF: SMUPowerState::Auto)
//   garnet-idle-dpm=0   disables activity-driven SMU GFXCLK idle governor (default ON)
//   garnet-subvp=1      opts into SubVP cold-phantom MALL bringup (default OFF; requires garnet-subvp-stage=1..4)
//   garnet-subvp-stage=<0..4>
//                       staged SubVP isolation when garnet-subvp=1:
//                         0 (default) = off (no phantom MMIO, no FAMS2_CONFIG, no DALSMC CAB, UCLK pinned)
//                         1           = A3 + phantom pipe MMIO only (no FAMS2_CONFIG, no DALSMC, UCLK pinned)
//                         2           = stage 1 + DMUB FAMS2_CONFIG submit (no DALSMC, UCLK pinned)
//                         3           = stage 2 + DALSMC CAB/FAMS2 handshake (UCLK remains pinned)
//                         4           = stage 3 + UCLK unpin allowed on valid Fams2ModeProof
//   garnet-mall=0       kill-switch disabling SubVP MALL even if garnet-subvp=1 is set
inline bool gfx_cg_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}
inline bool det0_expand_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}
inline bool uclk_force_pin(bool present, uint32_t value) {
	return present && value == 1u;
}
inline bool gfxoff_opt_in(bool present, uint32_t value) {
	return !present || value != 0u;
}
inline bool idle_clamp_enabled(bool present, uint32_t value) {
	return present && value != 0u;
}
inline bool fams2_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}
inline bool mall_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}
inline bool subvp_opt_in(bool present, uint32_t value) {
	return present && value == 1u;
}
inline bool subvp_mall_allowed(bool subvpPresent, uint32_t subvpValue,
                               bool mallPresent, uint32_t mallValue) {
	return subvp_opt_in(subvpPresent, subvpValue) && mall_enabled(mallPresent, mallValue);
}

enum class SubvpStage : uint8_t {
	kOff             = 0u,
	kPhantomMmioOnly = 1u,
	kFams2Config     = 2u,
	kDalsmcCab       = 3u,
	kFullUnpin       = 4u,
};

inline SubvpStage subvp_stage(bool subvpPresent, uint32_t subvpValue,
                              bool stagePresent, uint32_t stageValue,
                              bool mallPresent, uint32_t mallValue) {
	if (!subvp_mall_allowed(subvpPresent, subvpValue, mallPresent, mallValue)) return SubvpStage::kOff;
	if (!stagePresent || stageValue == 0u || stageValue > static_cast<uint32_t>(SubvpStage::kFullUnpin)) {
		return SubvpStage::kOff;
	}
	return static_cast<SubvpStage>(stageValue);
}
inline bool idle_dpm_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

constexpr uint8_t kFams21Version = (2u << 5) | 1u;

struct Fams2ModeProof {
	bool allowed;
	bool dalActive;
	bool dmlPstateSupported;
	bool configCompleted;
	bool mallProgrammed;
	uint8_t fwVersion;
	uint64_t configGeneration;
	uint64_t liveModeGeneration;
	bool underflowLatched;
};

// Activity-driven SMU GFXCLK idle governor:
// Keeps SMUPowerState::Auto during sustained interactive/3D/compute workloads and drops
// to SMUPowerState::Low (kIdleDpmLowMaxMhz soft ceiling) after 4000 ms without heavy work
// or sustained frame rate. Sparse idle desktop refreshes (< 12 Hz) settle in Low; bursts
// (>= 16 Hz), heavy/compute submits, or any single frame still running at the 50 ms hwBusy
// probe boost back to Auto. Bypassed when garnet-idle-dpm=0, garnet-idle-clamp=1, or
// manual power state override is active.
constexpr uint64_t kIdleDpmTimeoutNs          = 4000ULL * 1000ULL * 1000ULL; // 4000 ms
constexpr uint32_t kIdleDpmLowMaxMhz          = 600u; // Low soft GFXCLK max (low idle power without high-Hz wake stalls)

struct SoftGfxclkRange {
	uint16_t minMhz { 0u }; // 0 = stock floor
	uint16_t maxMhz { 0u }; // 0 = stock ceiling
};

// Validates a user-requested soft GFXCLK range against live DPM table bounds.
constexpr bool validate_soft_gfxclk_range(uint16_t minMhz, uint16_t maxMhz,
                                          uint16_t dpmMinMhz, uint16_t dpmMaxMhz) {
	if (minMhz == 0u && maxMhz == 0u) return true;
	if (dpmMinMhz == 0u || dpmMaxMhz == 0u || dpmMinMhz > dpmMaxMhz) return false;
	if (minMhz != 0u && (minMhz < dpmMinMhz || minMhz > dpmMaxMhz)) return false;
	if (maxMhz != 0u && (maxMhz < dpmMinMhz || maxMhz > dpmMaxMhz)) return false;
	if (minMhz != 0u && maxMhz != 0u && minMhz > maxMhz) return false;
	return true;
}

// Resolves effective GFXCLK SetSoftMinByFreq / SetSoftMaxByFreq targets for an
// SMUPowerState transition while preserving any active user soft min/max range.
// Idle Low never drops below user minMhz and Auto never unclamps past user maxMhz.
constexpr void resolve_power_state_gfxclk_range(uint32_t state,
                                                SoftGfxclkRange userRange,
                                                uint32_t peakMhz,
                                                uint32_t *outMinMhz,
                                                uint32_t *outMaxMhz) {
	uint32_t minMhz = userRange.minMhz;
	uint32_t maxMhz = (userRange.maxMhz != 0u) ? static_cast<uint32_t>(userRange.maxMhz) : 0xFFFFu;

	switch (state) {
	case 0u: // SMUPowerState::Auto
	case 2u: // SMUPowerState::Nominal
		break;
	case 1u: { // SMUPowerState::Low
		uint32_t lowCap = kIdleDpmLowMaxMhz;
		if (userRange.minMhz != 0u && userRange.minMhz > lowCap) {
			lowCap = userRange.minMhz;
		}
		if (userRange.maxMhz != 0u && userRange.maxMhz < lowCap) {
			lowCap = userRange.maxMhz;
		}
		maxMhz = lowCap;
		break;
	}
	case 3u: { // SMUPowerState::High
		minMhz = (userRange.minMhz > 1500u) ? static_cast<uint32_t>(userRange.minMhz) : 1500u;
		if (userRange.maxMhz != 0u) {
			if (minMhz > userRange.maxMhz) minMhz = userRange.maxMhz;
			maxMhz = userRange.maxMhz;
		} else {
			maxMhz = 0u;
		}
		break;
	}
	case 4u: { // SMUPowerState::Peak
		if (peakMhz != 0u) {
			minMhz = (userRange.maxMhz != 0u && userRange.maxMhz < peakMhz)
			             ? static_cast<uint32_t>(userRange.maxMhz)
			             : peakMhz;
		}
		break;
	}
	default:
		break;
	}

	if (outMinMhz) *outMinMhz = minMhz;
	if (outMaxMhz) *outMaxMhz = maxMhz;
}
constexpr uint32_t kIdleDpmBoostSubmits       = 4u;   // >= 4 submits / 250 ms fallback when SMU activity is unknown
constexpr uint32_t kIdleDpmKeepAutoSubmits    = 3u;   // >= 3 submits / 250 ms fallback when SMU activity is unknown
constexpr uint32_t kIdleDpmWsAnimSubmits      = 24u;  // >= 24 WindowServer submits / 250 ms (~>=50 Hz UI anim; above 30 FPS idle)
constexpr uint32_t kIdleDpmBusyProbeMs        = 50u;  // quick probe after a light submit while Low
constexpr uint32_t kIdleDpmWindowRemainMs     = 200u; // remaining 250 ms rate window after 50 ms probe
constexpr uint32_t kIdleDpmUmqWatchMs         = 16u;  // user-queue check while Low; a doorbell write never enters the kernel
constexpr uint32_t kIdleDpmUmqConfirmMs       = 8u;   // second check after the first one found work
constexpr uint32_t kIdleDpmLowActivityMaxPct  = 15u;  // SMU AverageGfxActivity <= 15% allows Low despite 30 FPS submits
constexpr uint32_t kIdleDpmUnknownActivityPct = 0xFFFFu; // no fresh/verified SMU metrics sample available
constexpr uint64_t kIdleDpmProbeActRefreshNs  = 40ULL * 1000ULL * 1000ULL;   // < 50 ms probe window so bursts never hit stale idle cache
constexpr uint64_t kIdleDpmAutoActRefreshNs   = 500ULL * 1000ULL * 1000ULL;  // 500 ms SMU activity refresh while Auto
constexpr uint64_t kIdleDpmActStaleNs         = 2000ULL * 1000ULL * 1000ULL; // 2 s max cached SMU activity TTL

constexpr bool idle_dpm_activity_cache_fresh(uint64_t sampleTsNs, uint64_t nowNs,
                                             uint64_t maxAgeNs, uint64_t minFreshNs = 0ULL) {
	return sampleTsNs != 0ULL && sampleTsNs >= minFreshNs &&
	       nowNs >= sampleTsNs && (nowNs - sampleTsNs) < maxAgeNs;
}

// Immediate Low -> Auto boost check on light submits: high-rate WindowServer animation
// bursts wake without waiting for the 50 ms probe even when pre-burst SMU activity was low.
constexpr bool idle_dpm_light_burst_boost(uint32_t lightSubmits, uint32_t wsSubmits,
                                          uint32_t cachedGfxActivityPct) {
	if (wsSubmits >= kIdleDpmWsAnimSubmits) return true;
	const bool knownLowActivity = (cachedGfxActivityPct <= kIdleDpmLowActivityMaxPct);
	return !knownLowActivity && (lightSubmits >= kIdleDpmBoostSubmits);
}

// Explicit compute submits always wake immediately; WindowServer GFX stays light;
// non-WS GFX submits stay light when SMU confirms low GPU utilization (<= 15%).
constexpr bool idle_dpm_submit_heavy(uint32_t ipType, bool wsSession,
                                     uint32_t gfxActivityPct = kIdleDpmUnknownActivityPct) {
	if (ipType == 1u /* RDNA4N_HW_IP_COMPUTE */) return true;
	if (wsSession) return false;
	if (ipType == 0u /* RDNA4N_HW_IP_GFX */ &&
	    gfxActivityPct <= kIdleDpmLowActivityMaxPct) {
		return false;
	}
	return true;
}

enum class UmqActivity : uint8_t { None = 0, Gfx = 1, Compute = 2 };

struct UmqWatchHint {
	bool note;    // report a submit to the governor
	bool heavy;   // same weight as the matching kernel submit
	bool compute; // also report it to the compute workload profile
};

// What the user-queue check reports while Low: the same hints a kernel submit of that type gives.
// Work that is gone at the second check was too short to need the full clock, so it reports nothing.
constexpr UmqWatchHint idle_dpm_umq_watch(UmqActivity activity, bool busyBefore, uint32_t gfxActivityPct) {
	if (activity == UmqActivity::None || !busyBefore) return { false, false, false };
	const bool compute = (activity == UmqActivity::Compute);
	return { true, idle_dpm_submit_heavy(compute ? 1u : 0u, /*wsSession=*/false, gfxActivityPct), compute };
}

enum class IdleDpmAction : uint8_t {
	None    = 0,
	SetAuto = 1, // Low -> Auto transition
	SetLow  = 2, // Auto -> Low transition
};

struct IdleDpmGovernor {
	static constexpr uint32_t kStateAuto   = 0u; // matches SMUPowerState::Auto
	static constexpr uint32_t kStateLow    = 1u; // matches SMUPowerState::Low
	// Hold Auto during early boot and resume so desktop bring-up does not stall in Low.
	static constexpr uint64_t kBootGraceNs = 15ULL * 1000ULL * 1000ULL * 1000ULL;

	bool     enabled         { false };
	bool     idleClamp       { false };
	bool     manualOverride  { false };
	bool     lowProbePending { false };
	uint32_t currentState    { kStateAuto };
	uint32_t inFlight        { 0u };
	uint64_t lastActiveNs    { 0ull };
	uint64_t idleTimeoutNs   { kIdleDpmTimeoutNs };
	uint64_t graceUntilNs    { 0ull };
	uint32_t boostCount      { 0u };
	uint32_t idleDropCount   { 0u };

	void init(bool dpmEnabled, bool clampEnabled, uint64_t nowNs,
	          uint64_t timeoutNs = kIdleDpmTimeoutNs,
	          uint64_t graceNs = kBootGraceNs) {
		enabled         = dpmEnabled;
		idleClamp       = clampEnabled;
		manualOverride  = false;
		lowProbePending = false;
		currentState    = clampEnabled ? kStateLow : kStateAuto;
		inFlight        = 0u;
		lastActiveNs    = nowNs;
		idleTimeoutNs   = timeoutNs;
		graceUntilNs    = (graceNs > (UINT64_MAX - nowNs)) ? UINT64_MAX : (nowNs + graceNs);
		boostCount      = 0u;
		idleDropCount   = 0u;
	}

	bool active() const {
		return enabled && !idleClamp && !manualOverride;
	}

	bool is_low() const {
		return currentState == kStateLow;
	}

	void on_manual_override(uint32_t state) {
		manualOverride  = true;
		lowProbePending = false;
		currentState    = state;
	}

	IdleDpmAction on_submit_begin(uint64_t nowNs) {
		if (inFlight != UINT32_MAX) inFlight++;
		if (nowNs > lastActiveNs) lastActiveNs = nowNs;
		if (!active()) return IdleDpmAction::None;
		return (currentState == kStateLow) ? IdleDpmAction::SetAuto : IdleDpmAction::None;
	}

	void on_submit_end(uint64_t nowNs) {
		if (inFlight > 0u) inFlight--;
		if (nowNs > lastActiveNs) lastActiveNs = nowNs;
	}

	// Heavy/compute/burst activity: immediately refreshes idle clock and boosts Low -> Auto.
	IdleDpmAction on_activity(uint64_t nowNs) {
		if (nowNs > lastActiveNs) lastActiveNs = nowNs;
		if (!active()) return IdleDpmAction::None;
		return (currentState == kStateLow) ? IdleDpmAction::SetAuto : IdleDpmAction::None;
	}

	// Two-stage probe while in Low (50 ms busy check -> 200 ms rate-window completion).
	IdleDpmAction on_low_probe(uint64_t nowNs, bool hwBusy, uint32_t lightSubmits,
	                           uint32_t *nextProbeMs, bool *resetWindow,
	                           uint32_t gfxActivityPct = kIdleDpmUnknownActivityPct,
	                           bool computeBusy = false,
	                           uint32_t wsSubmits = 0u) {
		if (nextProbeMs) *nextProbeMs = 0u;
		if (resetWindow) *resetWindow = false;
		if (!active() || currentState != kStateLow) {
			lowProbePending = false;
			if (resetWindow) *resetWindow = true;
			return IdleDpmAction::None;
		}
		const bool activityKnown = (gfxActivityPct <= 100u);
		const bool activityHeavy = activityKnown && (gfxActivityPct > kIdleDpmLowActivityMaxPct);
		const bool wsAnimActive  = (wsSubmits >= kIdleDpmWsAnimSubmits);
		const bool shouldBoost   = (inFlight > 0u) || computeBusy || wsAnimActive ||
		                           (activityKnown
		                                ? activityHeavy
		                                : (hwBusy || lightSubmits >= kIdleDpmBoostSubmits));
		if (shouldBoost) {
			lowProbePending = false;
			if (resetWindow) *resetWindow = true;
			if (nowNs > lastActiveNs) lastActiveNs = nowNs;
			return IdleDpmAction::SetAuto;
		}
		if (!lowProbePending) {
			lowProbePending = true;
			if (nextProbeMs) *nextProbeMs = kIdleDpmWindowRemainMs;
			return IdleDpmAction::None;
		}
		lowProbePending = false;
		if (resetWindow) *resetWindow = true;
		return IdleDpmAction::None;
	}

	IdleDpmAction on_tick(uint64_t nowNs, bool hwBusy, uint32_t sampledSubmits = 0u,
	                      uint32_t gfxActivityPct = kIdleDpmUnknownActivityPct,
	                      bool computeBusy = false,
	                      uint32_t wsSubmits = 0u) {
		if (!active()) return IdleDpmAction::None;
		const bool activityKnown = (gfxActivityPct <= 100u);
		const bool activityHeavy = activityKnown && (gfxActivityPct > kIdleDpmLowActivityMaxPct);
		const bool wsAnimActive  = (wsSubmits >= kIdleDpmWsAnimSubmits);
		const bool busyNow       = (inFlight > 0u) || computeBusy || wsAnimActive ||
		                           (activityKnown ? activityHeavy : hwBusy);
		if (busyNow) {
			if (nowNs > lastActiveNs) lastActiveNs = nowNs;
			return (currentState == kStateLow) ? IdleDpmAction::SetAuto : IdleDpmAction::None;
		}
		if (currentState == kStateLow) {
			if (!activityKnown && sampledSubmits >= kIdleDpmBoostSubmits) {
				if (nowNs > lastActiveNs) lastActiveNs = nowNs;
				return IdleDpmAction::SetAuto;
			}
			return IdleDpmAction::None;
		}
		if (!activityKnown && sampledSubmits >= kIdleDpmKeepAutoSubmits) {
			if (nowNs > lastActiveNs) lastActiveNs = nowNs;
			return IdleDpmAction::None;
		}
		if (nowNs < graceUntilNs) return IdleDpmAction::None;
		if (nowNs >= lastActiveNs && (nowNs - lastActiveNs) >= idleTimeoutNs) {
			return IdleDpmAction::SetLow;
		}
		return IdleDpmAction::None;
	}

	void commit(IdleDpmAction action, bool ok) {
		if (!ok) return;
		lowProbePending = false;
		if (action == IdleDpmAction::SetAuto) {
			currentState = kStateAuto;
			boostCount++;
		} else if (action == IdleDpmAction::SetLow) {
			currentState = kStateLow;
			idleDropCount++;
		}
	}
};

struct LadderPowerPlan {
	bool enableCg;
	bool cgIncludeSdma1;
	bool forceLowClamp;
	bool startIdleDpm;
	bool allowGfxOff;
};

// Post-ladder power-exit policy: once SMU is online, a failed bring-up stage
// always clamps GFXCLK to Low (avoiding an ungated GC stuck in Auto) and never
// arms the idle-DPM governor or GFXOFF.
inline LadderPowerPlan ladder_exit_power_plan(bool ladderOk,
                                              bool smuOnline,
                                              bool rlcReady,
                                              bool sdma1Ready,
                                              bool cgAllowed,
                                              bool idleClamp,
                                              bool idleDpmEnabled) {
	if (!smuOnline) return {false, false, false, false, false};
	const bool enableCg = rlcReady && cgAllowed;
	const bool cgIncludeSdma1 = enableCg && sdma1Ready;
	if (!ladderOk) {
		return {enableCg, cgIncludeSdma1, true, false, false};
	}
	return {enableCg, cgIncludeSdma1, idleClamp, idleDpmEnabled && !idleClamp, true};
}

// Minimum DET0 buffer time and VBLANK duration required to safely absorb GDDR6 UCLK
// P-state switch blackouts (~400 us switch + prefetch/urgent latency) without DMUB FAMS2.
// Without a valid Fams2ModeProof (including multi-display disarmed states), modes below
// 600 us VBLANK (e.g. 462-465 us QHD/4K@60Hz) can underflow during concurrent VCN decode
// and therefore hold UCLK pinned unless FAMS2 is proven active.
constexpr uint32_t kUclkUnpinMinDetBufUs = 250u;
constexpr uint32_t kUclkUnpinMinVblankUs = 600u;
constexpr uint32_t kDet0ExpandedBytes    = 9u * 65536u; // 576 KiB (9 x 64 KiB CRB segments)

inline uint32_t det0_buffer_us(uint32_t detBytes, uint32_t hActive, uint32_t hTotal,
                               uint64_t pixelClockHz, uint32_t bppBytes = 4u) {
	if (detBytes == 0u || hActive == 0u || hTotal < hActive || pixelClockHz == 0u || bppBytes == 0u)
		return 0u;
	const uint64_t num = static_cast<uint64_t>(detBytes) * static_cast<uint64_t>(hTotal);
	if (num > (UINT64_MAX / 1000000ULL)) return 0u;
	const uint64_t rowBytes = static_cast<uint64_t>(hActive) * static_cast<uint64_t>(bppBytes);
	if (rowBytes == 0u || pixelClockHz > (UINT64_MAX / rowBytes)) return 0u;
	const uint64_t denom = rowBytes * pixelClockHz;
	const uint64_t us = (num * 1000000ULL) / denom;
	return us > 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<uint32_t>(us);
}

inline uint32_t vblank_us(uint32_t vActive, uint32_t vTotal, uint32_t hTotal,
                          uint64_t pixelClockHz) {
	if (vActive == 0u || vTotal <= vActive || hTotal == 0u || pixelClockHz == 0u) return 0u;
	const uint64_t blankPx = static_cast<uint64_t>(vTotal - vActive) * static_cast<uint64_t>(hTotal);
	if (blankPx > (UINT64_MAX / 1000000ULL)) return 0u;
	const uint64_t us = (blankPx * 1000000ULL) / pixelClockHz;
	return us > 0xFFFFFFFFULL ? 0xFFFFFFFFu : static_cast<uint32_t>(us);
}

inline bool fams2_proof_valid(const Fams2ModeProof &proof) {
	return !proof.underflowLatched && proof.allowed && proof.dalActive &&
	       proof.dmlPstateSupported && proof.configCompleted && proof.mallProgrammed &&
	       proof.fwVersion == kFams21Version && proof.configGeneration != 0u &&
	       proof.configGeneration == proof.liveModeGeneration;
}

inline bool uclk_unpin_safe_for_mode(bool uclkForcePin, bool det0Expanded, bool dscEnabled,
                                     uint32_t detBufUs, uint32_t vblankUs,
                                     const Fams2ModeProof &proof = {}) {
	if (uclkForcePin || proof.underflowLatched) return false;
	if (fams2_proof_valid(proof)) return true;
	return det0Expanded && !dscEnabled && detBufUs >= kUclkUnpinMinDetBufUs &&
	       vblankUs >= kUclkUnpinMinVblankUs;
}

// RLC_SAFE_MODE (GC BASE_IDX 1, offset 0x0980)
constexpr uint32_t kRlcSafeModeCmdMask    = 0x00000001u;
constexpr uint32_t kRlcSafeModeMsgShift   = 1u;
constexpr uint32_t kRlcSafeModeEnterVal   = kRlcSafeModeCmdMask | (1u << kRlcSafeModeMsgShift);
constexpr uint32_t kRlcSafeModeExitVal    = kRlcSafeModeCmdMask;

// RLC_CGTT_MGCG_OVERRIDE (GC BASE_IDX 1, offset 0x4c48)
constexpr uint32_t kCgttRlcRepeaterFgcgOverride   = 0x00000001u; // bit 0
constexpr uint32_t kCgttRlcSclkOverride           = 0x00000002u; // bit 1
constexpr uint32_t kCgttGfxipMgcgOverride         = 0x00000004u; // bit 2
constexpr uint32_t kCgttGfxipCgcgOverride         = 0x00000008u; // bit 3
constexpr uint32_t kCgttGfxipCglsOverride         = 0x00000010u; // bit 4
constexpr uint32_t kCgttGrbmSclkOverride          = 0x00000020u; // bit 5
// bit 6 = GFXIP_MGLS_OVERRIDE (not enabled on GFX12 in upstream soc24.c)
constexpr uint32_t kCgttGfxipGfx3dCgOverride      = 0x00000080u; // bit 7
constexpr uint32_t kCgttGfxipFgcgOverride         = 0x00000100u; // bit 8
constexpr uint32_t kCgttGfxipRepeaterFgcgOverride = 0x00000200u; // bit 9
constexpr uint32_t kCgttPerfmonClockState         = 0x00000400u; // bit 10

constexpr uint32_t kCgttEnableClearMask =
	kCgttRlcRepeaterFgcgOverride | kCgttRlcSclkOverride | kCgttGfxipMgcgOverride |
	kCgttGfxipCgcgOverride | kCgttGfxipCglsOverride | kCgttGrbmSclkOverride |
	kCgttGfxipGfx3dCgOverride | kCgttGfxipFgcgOverride |
	kCgttGfxipRepeaterFgcgOverride | kCgttPerfmonClockState; // 0x000007BFu

constexpr uint32_t kCgttDisableSetMask =
	kCgttRlcRepeaterFgcgOverride | kCgttRlcSclkOverride | kCgttGfxipMgcgOverride |
	kCgttGrbmSclkOverride | kCgttGfxipFgcgOverride |
	kCgttGfxipRepeaterFgcgOverride | kCgttPerfmonClockState; // 0x00000727u

// RLC_CGCG_CGLS_CTRL (0x4c49) & RLC_CGCG_CGLS_CTRL_3D (0x4cc5)
constexpr uint32_t kCgcgEnMask              = 0x00000001u;
constexpr uint32_t kCglsEnMask              = 0x00000002u;
constexpr uint32_t kCglsRepCompDelayMask    = 0x000000FCu; // shift 2, value 0x0F
constexpr uint32_t kCgcgIdleThreshMask      = 0x07FFFF00u; // shift 8, value 0x36
constexpr uint32_t kCgcgCglsEnableBits      =
	kCgcgEnMask | kCglsEnMask | (0x0Fu << 2) | (0x36u << 8); // 0x0000363Fu

// CP_RB_WPTR_POLL_CNTL (GC BASE_IDX 0, offset 0x0f62): IDLE_POLL_COUNT=0x0090, POLL_FREQ=0x0100
constexpr uint32_t kCpRbWptrPollVal = (0x0090u << 16) | 0x0100u; // 0x00900100u

// CP_INT_CNTL (0x1de9) & CP_INT_CNTL_RING0 (0x1e0a): bits 18..21
constexpr uint32_t kCpIntIdleBitsMask =
	(1u << 18) | (1u << 19) | (1u << 20) | (1u << 21); // CMP_BUSY|CNTX_BUSY|CNTX_EMPTY|GFX_IDLE

// SDMA0_RLC_CGCG_CTRL (0x0055) & SDMA1_RLC_CGCG_CTRL (0x0655): bit 1 = CGCG_INT_ENABLE
constexpr uint32_t kSdmaRlcCgcgIntEnMask = 0x00000002u;

inline uint32_t gfx12_cgtt_mgcg_override(uint32_t cur, bool enable) {
	return enable ? (cur & ~kCgttEnableClearMask) : (cur | kCgttDisableSetMask);
}

inline uint32_t gfx12_cgcg_cgls_ctrl(uint32_t cur, bool enable) {
	if (!enable) return cur & ~(kCgcgEnMask | kCglsEnMask);
	return (cur & ~(kCglsRepCompDelayMask | kCgcgIdleThreshMask)) | kCgcgCglsEnableBits;
}

inline uint32_t gfx12_cp_rb_wptr_poll_cntl(uint32_t) {
	return kCpRbWptrPollVal;
}

inline uint32_t gfx12_cp_int_cntl_idle(uint32_t cur, bool enable) {
	return enable ? (cur | kCpIntIdleBitsMask) : (cur & ~kCpIntIdleBitsMask);
}

inline uint32_t gfx12_sdma_rlc_cgcg_ctrl(uint32_t cur, bool enable) {
	return enable ? (cur | kSdmaRlcCgcgIntEnMask) : (cur & ~kSdmaRlcCgcgIntEnMask);
}

// Upstream GFX12 64-bit doorbell addressing (gfx_v12_0.c, mes_v12_0.c, sdma_v7_0.c):
// DoorbellIndex stores 64-bit QWORD slot indices; ring->doorbell_index is the
// even BAR2 DWORD index (`qwordIndex << 1`), and CP_*_DOORBELL_RANGE_{LOWER,UPPER}
// encode `(qwordIndex * 2) << 2` (byte offset).
inline uint32_t gfx12_doorbell_dword_index(uint32_t qwordIndex) {
	return qwordIndex << 1;
}

inline uint32_t gfx12_cp_doorbell_range_reg(uint32_t qwordIndex) {
	return (qwordIndex * 2u) << 2;
}

// CP_STAT bit 31 (CP_BUSY) remains asserted while the MES microcontroller is running.
// Ignore bit 31 when polling CP idle with MES active; require all bits clear when MES is halted.
constexpr uint32_t kCpStatMesBusyBit = 0x80000000u;

constexpr bool cp_stat_is_idle(uint32_t cpStat, bool mesActive) {
	const uint32_t effective = mesActive ? (cpStat & ~kCpStatMesBusyBit) : cpStat;
	return effective == 0u;
}

}  // namespace rdna4pwr
