#pragma once

#include <stdint.h>

namespace rdna4cpw {

constexpr uint32_t kWorkloadDefault     = 0x01u;     // WORKLOAD_PPLIB_DEFAULT_BIT (bit 0)
constexpr uint32_t kWorkloadVr          = 0x10u;     // WORKLOAD_PPLIB_VR_BIT (bit 4; never set)
constexpr uint32_t kWorkloadCompute     = 0x20u;     // WORKLOAD_PPLIB_COMPUTE_BIT (bit 5)
constexpr uint32_t kDsGfxclkMask        = 1u << 10;  // FEATURE_DS_GFXCLK_BIT
constexpr uint64_t kLeaseNs             = 5000000000ull; // 5 s lease avoids thrashing across brief pauses
constexpr uint64_t kGfxWindowNs         = 200000000ull;  // ~250 ms poll window with timer jitter margin
constexpr uint32_t kGfxSustainedSubmits      = 6u;      // fallback threshold when SMU activity is unknown
constexpr uint32_t kGfxEnterWindows          = 3u;      // 3 consecutive sustained windows (~750 ms)
constexpr uint32_t kGfxComputeMinActivityPct = 60u;     // sustained SMU AverageGfxActivity >= 60% for GFX-ring COMPUTE
constexpr uint32_t kGfxActivityUnknownPct    = 0xFFFFu; // no fresh/verified SMU metrics sample available

enum class Mode : uint32_t {
	Auto     = 0u,
	ForceOn  = 1u,
	ForceOff = 2u,
};

constexpr Mode initial_mode(bool idleClamp) {
	return idleClamp ? Mode::ForceOff : Mode::Auto;
}

enum class DsState : uint32_t {
	Unsupported = 0u,
	Enabled     = 1u,
	Suppressed  = 2u,
	CtlFailed   = 3u,
};

struct State {
	Mode     mode             { Mode::Auto };
	bool     busyBoostEnabled { true };
	bool     active           { false };
	bool     dirty            { false };
	uint32_t videoReq      { 0u };                // last mask VCN asked for (0 = default)
	uint32_t applied       { kWorkloadDefault };  // last mask PMFW acknowledged
	DsState  ds            { DsState::Unsupported };
	uint64_t lastKcqNs     { 0ull };
	uint64_t gfxWinStartNs { 0ull };
	uint32_t gfxWinSubmits { 0u };
	uint32_t gfxStreak     { 0u };
	bool     gfxWinBusy    { false };
};

inline void reset_gfx_window(State &s) {
	s.gfxWinStartNs = 0ull;
	s.gfxWinSubmits = 0u;
	s.gfxStreak     = 0u;
	s.gfxWinBusy    = false;
}

constexpr bool gfx_pending(const State &s) {
	return s.gfxWinStartNs != 0ull || s.gfxStreak != 0u;
}

// Gate non-WindowServer GFX submits so sporadic UI/resize bursts and low-utilization
// 30 FPS desktop apps stay on DEFAULT workload with DS_GFXCLK enabled, while sustained
// heavy GFX workloads (SMU AverageGfxActivity >= 60% for 3 consecutive windows, or
// submit-rate fallback when SMU metrics are unavailable) enter COMPUTE.
inline void observe_gfx(State &s, uint64_t nowNs, uint64_t firstGfxNs,
                        uint32_t newGfxSubmits, bool ringBusy,
                        uint32_t gfxActivityPct = kGfxActivityUnknownPct) {
	if (newGfxSubmits > 0u) {
		if (s.gfxWinStartNs == 0ull) {
			s.gfxWinStartNs = (firstGfxNs != 0ull && firstGfxNs <= nowNs) ? firstGfxNs : nowNs;
		}
		const uint32_t rem = UINT32_MAX - s.gfxWinSubmits;
		s.gfxWinSubmits += (newGfxSubmits > rem) ? rem : newGfxSubmits;
	}
	if (s.gfxWinStartNs == 0ull) {
		if (s.gfxStreak == 0u || !ringBusy) {
			s.gfxStreak = 0u;
			return;
		}
		s.gfxWinStartNs = nowNs;
	}
	if (ringBusy && (s.gfxWinSubmits > 0u || s.gfxStreak > 0u)) {
		s.gfxWinBusy = true;
	}
	if (nowNs < s.gfxWinStartNs || (nowNs - s.gfxWinStartNs) < kGfxWindowNs) {
		return;
	}
	const bool activityKnown = (gfxActivityPct <= 100u);
	const bool sustained = activityKnown
	    ? (gfxActivityPct >= kGfxComputeMinActivityPct &&
	       (s.gfxWinSubmits > 0u || s.gfxWinBusy || s.gfxStreak > 0u))
	    : ((s.gfxWinSubmits >= kGfxSustainedSubmits) || s.gfxWinBusy);
	if (sustained) {
		if (s.gfxStreak < kGfxEnterWindows) ++s.gfxStreak;
		if (s.gfxStreak >= kGfxEnterWindows || s.active) {
			if (nowNs > s.lastKcqNs) s.lastKcqNs = nowNs;
		}
	} else {
		s.gfxStreak = 0u;
	}
	s.gfxWinSubmits = 0u;
	s.gfxWinBusy    = false;
	s.gfxWinStartNs = sustained ? nowNs : 0ull;
}

// Exclude VCN-owning sessions from COMPUTE GFXCLK boost so per-frame NV12/P010
// detile copies during video decode/encode do not pin GFXCLK to 3D/compute clocks.
constexpr bool should_note_compute_submit(uint32_t ipType, bool wsSession, bool videoSession) {
	if (videoSession) return false;
	return ipType == 1u /* RDNA4N_HW_IP_COMPUTE */ ||
	       (ipType == 0u /* RDNA4N_HW_IP_GFX */ && !wsSession);
}

// Smart Busy Boost gate: only heavy sustained compute/3D workloads (not WindowServer
// or VCN video/browser playback) may enter COMPUTE workload / boost clocks.
constexpr bool want_active(Mode m, uint64_t now, uint64_t lastKcq,
                           bool active, bool ringBusy,
                           bool busyBoostEnabled = true) {
	if (m == Mode::ForceOn) return true;
	if (m == Mode::ForceOff || !busyBoostEnabled) return false;
	return (active && ringBusy) ||
	       (lastKcq != 0ull && (now < lastKcq || (now - lastKcq) < kLeaseNs));
}

constexpr uint32_t compose(uint32_t videoReq, bool active) {
	const uint32_t base = (videoReq ? videoReq : kWorkloadDefault) & ~(kWorkloadVr | kWorkloadCompute);
	return (base ? base : kWorkloadDefault) | (active ? kWorkloadCompute : 0u);
}

struct Plan {
	bool     sendMask;
	uint32_t mask;
	int8_t   ds;  // -1 disable DS_GFXCLK, +1 re-enable, 0 none
};

constexpr Plan plan(const State &s, bool wantActive) {
	const uint32_t desired = compose(s.videoReq, wantActive);
	const bool sendMask = s.dirty || desired != s.applied;
	int8_t ds = 0;
	if (wantActive && s.ds == DsState::Enabled) ds = -1;
	else if (!wantActive && s.ds == DsState::Suppressed) ds = +1;
	return Plan{ sendMask, desired, ds };
}

inline void commit(State &s, const Plan &p, bool maskOk, bool dsOk) {
	const bool targetActive = (p.mask & kWorkloadCompute) != 0u;
	if (p.sendMask) {
		if (maskOk) {
			s.applied = p.mask;
			s.dirty   = false;
			s.active  = targetActive;
		} else {
			s.dirty = true;
		}
	} else {
		s.active = targetActive;
	}
	if (p.ds < 0) {
		if (!dsOk) s.ds = DsState::CtlFailed;
		else if (!p.sendMask || maskOk) s.ds = DsState::Suppressed;
	} else if (p.ds > 0) {
		s.ds = dsOk ? DsState::Enabled : DsState::CtlFailed;
	}
}

inline void on_resume(State &s) {
	s.dirty = true;
	if (s.ds == DsState::Suppressed) s.ds = DsState::Enabled;
}

}  // namespace rdna4cpw
