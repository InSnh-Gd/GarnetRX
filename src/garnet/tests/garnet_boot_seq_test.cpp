// Host unit tests for pure boot sequencing, default-ON latch helper, and ABI 4 display ops shape.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "amd/garnet_boot_default_pure.h"
#include "amd/garnet_boot_seq_pure.h"
#include "amd/native_disp_pure.h"

static int gFail = 0, gRun = 0;

static void expect(bool ok, const char *what) {
	gRun++;
	if (!ok) {
		gFail++;
		std::printf("FAIL: %s\n", what);
	}
}

static void expect_u(const char *what, uint64_t got, uint64_t want) {
	gRun++;
	if (got != want) {
		gFail++;
		std::printf("FAIL: %s: got %llu want %llu\n", what,
		            (unsigned long long)got, (unsigned long long)want);
	}
}

static void test_boot_default() {
	using garnetboot::on_unless_zero;
	expect(on_unless_zero(false, 0u), "absent (v=0) defaults ON");
	expect(on_unless_zero(false, 1u), "absent (v=1) defaults ON");
	expect(on_unless_zero(false, 2u), "absent (v=2) defaults ON");
	expect(!on_unless_zero(true, 0u), "explicit =0 disables");
	expect(on_unless_zero(true, 1u), "explicit =1 enables");
	expect(on_unless_zero(true, 2u), "explicit =2 enables");
	expect(on_unless_zero(true, 0xFFFFFFFFu), "explicit =0xFFFFFFFF enables");

	// Display latch and ABI 7 ops shape agree with default-ON and 224-byte table.
	expect_u("disp latch absent -> ON", rdna4disp::latch_value(false, 0u), rdna4disp::kLatchOn);
	expect_u("disp latch =0 -> OFF", rdna4disp::latch_value(true, 0u), rdna4disp::kLatchOff);
	expect_u("disp latch =1 -> ON", rdna4disp::latch_value(true, 1u), rdna4disp::kLatchOn);
	expect_u("disp latch =2 -> ON", rdna4disp::latch_value(true, 2u), rdna4disp::kLatchOn);

	const rdna4disp::OpsShape onShape = rdna4disp::ops_shape(true);
	const rdna4disp::OpsShape offShape = rdna4disp::ops_shape(false);
	expect_u("ops_shape(true) abi", onShape.abi, GARNET_METAL_ABI);
	expect_u("ops_shape(true) size", onShape.size, GARNET_METAL_OPS_V7);
	expect_u("ops_shape(true) dispFlags", onShape.dispFlags, GARNET_DISP_F_ON);
	expect_u("ops_shape(false) abi", offShape.abi, GARNET_METAL_ABI);
	expect_u("ops_shape(false) size", offShape.size, GARNET_METAL_OPS_V7);
	expect_u("ops_shape(false) dispFlags", offShape.dispFlags, 0u);
}

static garnetboot::Pre good_pre() {
	garnetboot::Pre p {};
	p.metalOn = true;
	p.stageFull = true;
	p.s1bOk = true;
	p.hung = false;
	p.auxOn = true;
	p.dispNub = false;
	p.m6 = false;
	return p;
}

static void test_precheck() {
	using namespace garnetboot;
	expect(precheck(good_pre()) == Reason::None, "all healthy passes precheck");

	// Each single refusal flips to its exact reason.
	{ Pre p = good_pre(); p.metalOn = false; expect(precheck(p) == Reason::MetalOff, "metalOff alone"); }
	{ Pre p = good_pre(); p.stageFull = false; expect(precheck(p) == Reason::StageOff, "stageOff alone"); }
	{ Pre p = good_pre(); p.s1bOk = false; expect(precheck(p) == Reason::S1b, "s1b alone"); }
	{ Pre p = good_pre(); p.hung = true; expect(precheck(p) == Reason::Hung, "hung alone"); }
	{ Pre p = good_pre(); p.auxOn = false; expect(precheck(p) == Reason::AuxOff, "auxOff alone"); }
	{ Pre p = good_pre(); p.dispNub = true; p.m6 = false; expect(precheck(p) == Reason::DispNub, "dispNub without m6"); }
	{ Pre p = good_pre(); p.dispNub = true; p.m6 = true; expect(precheck(p) == Reason::None, "dispNub with m6 passes"); }

	// Pre-boot multi-display override stays decoupled from default-ON garnet-dual-display.
	expect(!m6_preboot_override(false, 0u), "absent garnet-m6 does not bypass DispNub precheck");
	expect(!m6_preboot_override(false, 1u), "absent garnet-m6 with stale value stays OFF");
	expect(!m6_preboot_override(true, 0u), "garnet-m6=0 stays OFF");
	expect(!m6_preboot_override(true, 2u), "garnet-m6=2 stays OFF");
	expect(m6_preboot_override(true, 1u), "explicit garnet-m6=1 enables preboot override");
	{
		Pre p = good_pre();
		p.dispNub = true;
		p.m6 = m6_preboot_override(false, 0u);
		expect(precheck(p) == Reason::DispNub, "default boot with stale DispNub still refuses precheck");
	}

	// Strict priority order: metal > stage > s1b > hung > aux > dispNub&&!m6.
	{ Pre p = good_pre(); p.metalOn = false; p.stageFull = false; p.s1bOk = false; p.hung = true; p.auxOn = false; p.dispNub = true;
	  expect(precheck(p) == Reason::MetalOff, "order: metal first"); }
	{ Pre p = good_pre(); p.stageFull = false; p.s1bOk = false; p.hung = true; p.auxOn = false; p.dispNub = true;
	  expect(precheck(p) == Reason::StageOff, "order: stage before s1b"); }
	{ Pre p = good_pre(); p.s1bOk = false; p.hung = true; p.auxOn = false; p.dispNub = true;
	  expect(precheck(p) == Reason::S1b, "order: s1b before hung"); }
	{ Pre p = good_pre(); p.hung = true; p.auxOn = false; p.dispNub = true;
	  expect(precheck(p) == Reason::Hung, "order: hung before aux"); }
	{ Pre p = good_pre(); p.auxOn = false; p.dispNub = true;
	  expect(precheck(p) == Reason::AuxOff, "order: aux before dispNub"); }

	// Exhaustive 128-state sweep: exactly 3 combinations admit (m6=0/dispNub=0, m6=1/dispNub=0, m6=1/dispNub=1).
	uint32_t passed = 0;
	for (uint32_t m = 0; m < 128u; ++m) {
		Pre p {};
		p.metalOn = (m & 1u) != 0;
		p.stageFull = (m & 2u) != 0;
		p.s1bOk = (m & 4u) != 0;
		p.hung = (m & 8u) != 0;
		p.auxOn = (m & 16u) != 0;
		p.dispNub = (m & 32u) != 0;
		p.m6 = (m & 64u) != 0;
		const bool wantOk = p.metalOn && p.stageFull && p.s1bOk && !p.hung && p.auxOn && (!p.dispNub || p.m6);
		const Reason r = precheck(p);
		expect((r == Reason::None) == wantOk, "exhaustive precheck admits iff all gates pass");
		if (r == Reason::None) passed++;
	}
	expect_u("exactly 3 of 128 precheck combinations pass", passed, 3u);
}

static void test_step_fits_and_link_admits() {
	using namespace garnetboot;
	expect(kHoldCapMs == 15000u && kBootKcHoldCapMs == 45000u && kBootKcHoldCapMs < 60000u &&
	           kBootKcMatchBudgetMs == 20000u,
	       "outer hold safety ceilings stay strictly below XNU 60s busy timeout");

	expect(step_fits(0u, 0u), "0 + 0 fits");
	expect(step_fits(0u, kHoldCapMs), "0 + cap fits");
	expect(!step_fits(0u, kHoldCapMs + 1u), "0 + cap + 1 exceeds");
	expect(step_fits(kHoldCapMs - 2000u, 2000u), "exact remaining fits");
	expect(!step_fits(kHoldCapMs - 2000u + 1u, 2000u), "1 ms over remaining refused");
	expect(step_fits(kHoldCapMs, 0u), "at cap with 0 step fits");
	expect(!step_fits(kHoldCapMs, 1u), "at cap with 1 ms step refused");
	expect(!step_fits(kHoldCapMs + 1u, 0u), "past cap with 0 step refused");
	expect(!step_fits(UINT64_MAX, 0u), "UINT64_MAX elapsed does not overflow");
	expect(!step_fits(UINT64_MAX, 1u), "UINT64_MAX + 1 does not wrap");
	expect(!step_fits(UINT64_MAX - 10u, 5000u), "near-UINT64_MAX + step does not wrap");

	const State allStates[] = {
		State::Idle, State::Holding, State::Linking, State::Armed,
		State::ReadyHeadless, State::Skipped, State::Failed,
	};
	for (State s : allStates) {
		for (int held = 0; held < 2; ++held) {
			const bool want = (s == State::Linking) && (held != 0);
			expect(link_admits(s, held != 0) == want, "link_admits true only for Linking && holdHeld");
		}
	}
}

static void test_tokens() {
	using namespace garnetboot;
	const State states[] = {
		State::Idle, State::Holding, State::Linking, State::Armed,
		State::ReadyHeadless, State::Skipped, State::Failed,
	};
	std::set<std::string> stSeen;
	for (State s : states) {
		const char *tok = state_token(s);
		expect(tok != nullptr && tok[0] != '\0' && std::strcmp(tok, "UNKNOWN") != 0, "valid state token");
		stSeen.insert(tok);
	}
	expect_u("all 7 state tokens are distinct", stSeen.size(), 7u);
	expect(std::strcmp(state_token(static_cast<State>(250)), "UNKNOWN") == 0, "invalid state token fallback");

	const Reason reasons[] = {
		Reason::None, Reason::MetalOff, Reason::StageOff, Reason::S1b, Reason::Hung,
		Reason::AuxOff, Reason::DispNub, Reason::NoFramebuffer, Reason::NoWrangler,
		Reason::Agdc, Reason::AccelTimeout, Reason::Adopt, Reason::Arm,
		Reason::HoldTimeout, Reason::Stopped, Reason::WatchdogParked, Reason::WatchdogUnreadable,
	};
	std::set<std::string> rsSeen;
	for (Reason r : reasons) {
		const char *tok = reason_token(r);
		expect(tok != nullptr && tok[0] != '\0' && std::strcmp(tok, "unknown") != 0, "valid reason token");
		rsSeen.insert(tok);
	}
	expect_u("all 17 reason tokens are distinct", rsSeen.size(), 17u);
	expect(std::strcmp(reason_token(static_cast<Reason>(250)), "unknown") == 0, "invalid reason token fallback");
}

static void test_release_once_race() {
	using garnetboot::release_once;
	expect(!release_once(nullptr), "null pointer returns false");
	uint32_t zero = 0u;
	expect(!release_once(&zero) && zero == 0u, "release_once on 0 returns false");
	uint32_t two = 2u;
	expect(!release_once(&two) && two == 2u, "release_once only transitions 1 -> 0");

	constexpr int kThreads = 8;
	constexpr int kRounds = 200;
	for (int round = 0; round < kRounds; ++round) {
		uint32_t held = 1u;
		std::atomic<int> ready { 0 };
		std::atomic<bool> go { false };
		std::atomic<int> winners { 0 };
		std::vector<std::thread> workers;
		workers.reserve(kThreads);
		for (int t = 0; t < kThreads; ++t) {
			workers.emplace_back([&]() {
				ready.fetch_add(1, std::memory_order_acq_rel);
				while (!go.load(std::memory_order_acquire)) {}
				if (release_once(&held)) winners.fetch_add(1, std::memory_order_relaxed);
			});
		}
		while (ready.load(std::memory_order_acquire) < kThreads) {}
		go.store(true, std::memory_order_release);
		for (auto &th : workers) th.join();
		if (winners.load() != 1 || held != 0u) {
			expect(false, "8-thread release_once race must have exactly one winner and clear held");
			return;
		}
	}
	expect(true, "8-thread release_once race had exactly one winner across 200 rounds");
}

static garnetboot::ProbeGateIn good_probe_in() {
	garnetboot::ProbeGateIn in {};
	in.garnetArgPresent = false;
	in.garnetArgValue = 0u;
	in.asicSupported = true;
	in.isKicker = false;
	in.fwComplete = true;
	in.watchdogBypass = false;
	in.watchdogArmedThisBoot = false;
	in.watchdogCount = 0u;
	return in;
}

static void test_probe_gate_and_headless_boot() {
	using namespace garnetboot;

	// 1. All 4 fail-closed probe gates + unsupported PCI + priority order.
	expect(probe_gate(good_probe_in()) == ProbeVerdict::Admit, "healthy probe inputs admit");
	{
		ProbeGateIn in = good_probe_in();
		in.garnetArgPresent = true;
		in.garnetArgValue = 1u;
		expect(probe_gate(in) == ProbeVerdict::Admit, "garnet=1 admits");
	}
	{
		ProbeGateIn in = good_probe_in();
		in.garnetArgPresent = true;
		in.garnetArgValue = 0u;
		expect(probe_gate(in) == ProbeVerdict::KillSwitch, "garnet=0 kill-switch refuses");
	}
	{
		ProbeGateIn in = good_probe_in();
		in.asicSupported = false;
		expect(probe_gate(in) == ProbeVerdict::UnsupportedPci, "unsupported PCI refuses");
	}
	{
		ProbeGateIn in = good_probe_in();
		in.isKicker = true;
		expect(probe_gate(in) == ProbeVerdict::KickerSilicon, "kicker silicon (R9600D 7551 rev C8) refuses");
	}
	{
		ProbeGateIn in = good_probe_in();
		in.fwComplete = false;
		expect(probe_gate(in) == ProbeVerdict::FirmwareIncomplete, "incomplete chip firmware refuses");
	}
	{
		ProbeGateIn in = good_probe_in();
		in.watchdogCount = 1u;
		expect(probe_gate(in) == ProbeVerdict::Admit, "watchdog count 1 below threshold admits");
		in.watchdogCount = kWatchdogParkThreshold;
		expect(probe_gate(in) == ProbeVerdict::WatchdogParked, "watchdog count >= 2 parks");
		in.watchdogBypass = true;
		expect(probe_gate(in) == ProbeVerdict::Admit, "garnet-watchdog=0 bypasses parked count");
		in.watchdogBypass = false;
		in.watchdogArmedThisBoot = true;
		expect(probe_gate(in) == ProbeVerdict::Admit, "sibling probe sees already-armed boot without self-parking");
	}
	{
		ProbeGateIn in = good_probe_in();
		in.garnetArgPresent = true;
		in.garnetArgValue = 0u;
		in.asicSupported = false;
		in.isKicker = true;
		in.fwComplete = false;
		in.watchdogCount = 5u;
		expect(probe_gate(in) == ProbeVerdict::KillSwitch, "priority: kill-switch wins over everything");
		in.garnetArgPresent = false;
		expect(probe_gate(in) == ProbeVerdict::UnsupportedPci, "priority: unsupported PCI before kicker/fw/watchdog");
		in.asicSupported = true;
		expect(probe_gate(in) == ProbeVerdict::KickerSilicon, "priority: kicker before fw/watchdog");
		in.isKicker = false;
		expect(probe_gate(in) == ProbeVerdict::FirmwareIncomplete, "priority: firmware before watchdog");
	}

	// 2. Dual-GPU console preference probe score boost.
	expect_u("non-console GPU keeps base probe score",
	         static_cast<uint64_t>(probe_score_for_console(10000, false)), 10000u);
	expect_u("console GPU receives +5000 probe score boost",
	         static_cast<uint64_t>(probe_score_for_console(10000, true)), 15000u);
	expect(probe_score_for_console(10000, true) > probe_score_for_console(10000, false),
	       "console GPU deterministically outscores non-console GPU");
	expect(probe_score_for_console(INT32_MAX - 10, true) == INT32_MAX,
	       "probe score boost saturates safely without signed overflow");

	// 3. iGPU-primary + RDNA4-secondary headless transition (dispOn && terminal state).
	expect(display_boot_enabled(true, true), "disp latch ON + console FB -> display boot ON");
	expect(!display_boot_enabled(true, false), "disp latch ON + no console FB (iGPU primary) -> headless");
	expect(!display_boot_enabled(false, true), "disp latch OFF + console FB -> headless");
	expect(!display_boot_enabled(false, false), "disp latch OFF + no console FB -> headless");
	expect(terminal_ready_state(display_boot_enabled(true, true)) == State::Armed,
	       "console-owning GPU lands in ARMED");
	expect(terminal_ready_state(display_boot_enabled(true, false)) == State::ReadyHeadless,
	       "iGPU-primary + RDNA4-secondary lands in READY_HEADLESS");

	// 4. BootKC vs AuxKC hold cap selection, non-extending re-arm budget, backoff, late accel binding, and secondary display bringup.
	expect_u("AuxKC hold cap remains 15000 ms", hold_cap_ms(false), kHoldCapMs);
	expect_u("BootKC late-bind hold cap stays 45000 ms (< XNU 60 s busy timeout)", hold_cap_ms(true), kBootKcHoldCapMs);
	expect(step_fits_cap(20000u, 25000u, kBootKcHoldCapMs), "20 s + 25 s fits BootKC 45 s cap");
	expect(!step_fits_cap(41000u, 5000u, kBootKcHoldCapMs), "41 s elapsed + 5 s step exceeds BootKC 45 s cap");

	expect_u("rearm_match_timeout_ms returns remaining budget within cap",
	         rearm_match_timeout_ms(20000u, kBootKcHoldCapMs, kBootKcMatchBudgetMs), 25000u);
	expect_u("rearm_match_timeout_ms never extends total hold past capMs",
	         rearm_match_timeout_ms(40000u, kBootKcHoldCapMs, kBootKcMatchBudgetMs), 5000u);
	expect_u("rearm_match_timeout_ms returns 0 when outer cap already exhausted",
	         rearm_match_timeout_ms(kBootKcHoldCapMs, kBootKcHoldCapMs, kBootKcMatchBudgetMs), 0u);
	expect_u("rematch_backoff_ms attempt 0", rematch_backoff_ms(0u), 500u);
	expect_u("rematch_backoff_ms attempt 1", rematch_backoff_ms(1u), 1000u);
	expect_u("rematch_backoff_ms attempt 2", rematch_backoff_ms(2u), 2000u);
	expect_u("rematch_backoff_ms attempt 3+", rematch_backoff_ms(3u), 4000u);
	expect_u("rematch_backoff_ms attempt 10 saturates at 4000", rematch_backoff_ms(10u), 4000u);

	expect(link_admits_late(State::Linking, true, false, false, false),
	       "normal Linking + holdHeld admits accel link");
	expect(link_admits_late(State::Failed, false, true, false, false),
	       "late GarnetAccel arrival admitted after hold/accel timeout when offer stays open");
	expect(!link_admits_late(State::Failed, false, true, true, false),
	       "late GarnetAccel arrival refused once stop/cancel requested");
	expect(!link_admits_late(State::Failed, false, true, false, true),
	       "late GarnetAccel arrival refused when GPU is hung");
	expect(!link_admits_late(State::Failed, false, false, false, false),
	       "late GarnetAccel arrival refused when offer is closed");

	expect(should_bringup_secondary(true, true, false, false, State::Armed, Reason::None),
	       "secondary display bringup runs when Armed");
	expect(should_bringup_secondary(true, true, false, false, State::Failed, Reason::AccelTimeout),
	       "secondary display bringup still runs when GarnetAccel timed out");
	expect(should_bringup_secondary(true, true, false, false, State::Failed, Reason::HoldTimeout),
	       "secondary display bringup still runs when BootKC hold cap timed out");
	expect(should_bringup_secondary(true, true, false, false, State::Skipped, Reason::MetalOff),
	       "secondary display bringup still runs when garnet-metal=0");
	expect(!should_bringup_secondary(true, true, false, false, State::Skipped, Reason::WatchdogParked),
	       "parked boot keeps the primary display only");
	expect(!should_bringup_secondary(true, true, false, false, State::Skipped, Reason::WatchdogUnreadable),
	       "boot with an unreadable strike count keeps the primary display only");
	expect(!should_bringup_secondary(true, true, false, false, State::Failed, Reason::Stopped),
	       "secondary display bringup refused when driver is stopping");
	expect(!should_bringup_secondary(true, true, true, false, State::Armed, Reason::None),
	       "secondary display bringup refused when cancelReq is set");
	expect(!should_bringup_secondary(true, true, false, true, State::Failed, Reason::AccelTimeout),
	       "secondary display bringup refused when GPU is hung");
	expect(!should_bringup_secondary(true, false, false, false, State::Armed, Reason::None),
	       "secondary display bringup refused without primary framebuffer");
	expect(!should_bringup_secondary(false, true, false, false, State::ReadyHeadless, Reason::None),
	       "secondary display bringup refused in headless mode");
}

static void test_agdc_transient_retry() {
	using namespace garnetboot;
	using namespace rdna4agdc;
	// Every rdna4agdc::Status code classified explicitly: only transient demand-load/service-race
	// statuses retry; fatal ABI/layout/start/disabled/already-published statuses stop immediately.
	for (uint32_t st = 0u; st <= static_cast<uint32_t>(kStatusCount) + 2u; ++st) {
		const bool wantTransient =
			(st == kNoAgdc || st == kNoFamily || st == kNoFbPci ||
			 st == kNoWrangler || st == kHeld);
		expect(agdc_status_transient(st) == wantTransient,
		       "agdc_status_transient classifies transient vs fatal/terminal AGDC statuses");
	}
	expect(!agdc_status_transient(kPublished), "kPublished is not transient");
	expect(!agdc_status_transient(kAlready), "kAlready is not transient");
	expect(!agdc_status_transient(kOff), "kOff is fatal (not retried)");
	expect(!agdc_status_transient(kClassSize) && !agdc_status_transient(kCodeBytes) &&
	       !agdc_status_transient(kVtable) && !agdc_status_transient(kSlide),
	       "AGDC ABI/layout verification failures are never retried");
	expect(!agdc_status_transient(kAlloc) && !agdc_status_transient(kStartFailed) &&
	       !agdc_status_transient(kBadArg),
	       "AGDC alloc/start/arg failures are never retried");

	// Bounded backoff schedule: 50 -> 100 -> 200 -> 250 ms plateau, strictly positive and bounded.
	expect(agdc_retry_delay_ms(0u) == 50u, "AGDC retry attempt 0 waits 50 ms");
	expect(agdc_retry_delay_ms(1u) == 100u, "AGDC retry attempt 1 waits 100 ms");
	expect(agdc_retry_delay_ms(2u) == 200u, "AGDC retry attempt 2 waits 200 ms");
	expect(agdc_retry_delay_ms(3u) == 250u, "AGDC retry attempt 3 caps at 250 ms");
	expect(agdc_retry_delay_ms(100u) == 250u, "AGDC retry delay stays capped at 250 ms");
	expect(step_fits_cap(0u, agdc_retry_delay_ms(0u), kBootKcHoldCapMs),
	       "AGDC retry step fits inside BootKC hold cap");
	expect(!step_fits_cap(kBootKcHoldCapMs, agdc_retry_delay_ms(0u), kBootKcHoldCapMs),
	       "AGDC retry stops cleanly at hold cap ceiling");
}

static void test_v026_boot_robustness() {
	using namespace garnetboot;

	// P1-1: Safe Boot (-x) and Recovery/Installer boot-args scanning & probe gate.
	expect(boot_args_is_safe_mode("-x"), "bare -x detected as safe mode");
	expect(boot_args_is_safe_mode("-v keepsyms=1 -x debug=0x100"), "-x among boot-args detected");
	expect(!boot_args_is_safe_mode("-v -xfoo keepsyms=1"), "-xfoo is not -x");
	expect(!boot_args_is_safe_mode(""), "empty boot-args is not safe mode");
	expect(!boot_args_is_safe_mode(nullptr), "null boot-args is not safe mode");

	expect(boot_args_is_recovery_or_installer("rp0"), "bare rp0 detected as recovery");
	expect(boot_args_is_recovery_or_installer("-v root-dmg=file:///BaseSystem/BaseSystem.dmg"),
	       "root-dmg=... detected as recovery/installer");
	expect(boot_args_is_recovery_or_installer("auth-root-dmg=file:///macOS%20Install%20Data/BaseSystem.dmg -v"),
	       "auth-root-dmg=... detected as installer");
	expect(boot_args_is_recovery_or_installer("container-dmg=file:///System/Volumes/Update/SFR/BaseSystem.dmg"),
	       "container-dmg=... detected as installer");
	expect(!boot_args_is_recovery_or_installer("-v keepsyms=1 garnet=1"), "normal boot-args not recovery");
	expect(!boot_args_is_recovery_or_installer("rp00 my-root-dmg=1"), "partial token names do not false-match");

	expect(!safe_opt_in_enabled(false, 1u), "absent garnet-safe stays OFF");
	expect(!safe_opt_in_enabled(true, 0u), "garnet-safe=0 stays OFF");
	expect(!safe_opt_in_enabled(true, 2u), "garnet-safe=2 stays OFF");
	expect(safe_opt_in_enabled(true, 1u), "garnet-safe=1 enables opt-in");

	{
		ProbeGateIn in = good_probe_in();
		in.safeBoot = true;
		expect(probe_gate(in) == ProbeVerdict::SafeBoot, "Safe Boot (-x) declines by default");
		in.garnetSafeOptIn = true;
		expect(probe_gate(in) == ProbeVerdict::Admit, "Safe Boot (-x) with garnet-safe=1 admits");
	}
	{
		ProbeGateIn in = good_probe_in();
		in.recoveryOrInstaller = true;
		expect(probe_gate(in) == ProbeVerdict::RecoveryOrInstaller, "Recovery/Installer declines by default");
		in.garnetSafeOptIn = true;
		expect(probe_gate(in) == ProbeVerdict::Admit, "Recovery/Installer with garnet-safe=1 admits");
	}
	{
		ProbeGateIn in = good_probe_in();
		in.safeBoot = true;
		in.recoveryOrInstaller = true;
		in.asicSupported = false;
		expect(probe_gate(in) == ProbeVerdict::UnsupportedPci, "unsupported PCI still filtered before SafeBoot");
		in.asicSupported = true;
		in.garnetArgPresent = true;
		in.garnetArgValue = 0u;
		expect(probe_gate(in) == ProbeVerdict::KillSwitch, "garnet=0 wins over SafeBoot");
	}

	// P1-4: Dual RDNA4 console-owner preference in single-active-GPU claim.
	expect(single_gpu_claim_decide(false, true, false) == SingleGpuClaimVerdict::Admit,
	       "console-owning RDNA4 claims when slot free");
	expect(single_gpu_claim_decide(false, true, true) == SingleGpuClaimVerdict::Admit,
	       "console-owning RDNA4 claims even if sibling flag set");
	expect(single_gpu_claim_decide(false, false, true) == SingleGpuClaimVerdict::YieldToConsoleSibling,
	       "non-console RDNA4 yields when sibling RDNA4 owns boot console");
	expect(single_gpu_claim_decide(false, false, false) == SingleGpuClaimVerdict::Admit,
	       "non-console RDNA4 admits when iGPU owns boot console (no RDNA4 console sibling)");
	expect(single_gpu_claim_decide(true, true, false) == SingleGpuClaimVerdict::DeclineOtherActive,
	       "second GPU declined once another GPU is already active");

	// P1-7: AGDC/Wrangler graceful degradation & lateLinkOpen retention.
	expect(kWranglerAgdcCapMs > 0u && kWranglerAgdcCapMs < kHoldCapMs,
	       "Wrangler/AGDC budget stays strictly under AuxKC hold cap so accel offer still runs");
	expect(should_degrade_offer_on_agdc_failure(Reason::Agdc, false, false),
	       "AGDC failure degrades display and still offers accel");
	expect(should_degrade_offer_on_agdc_failure(Reason::NoWrangler, false, false),
	       "NoWrangler degrades display and still offers accel");
	expect(should_degrade_offer_on_agdc_failure(Reason::HoldTimeout, false, false),
	       "HoldTimeout on AGDC still degrades/offers when healthy");
	expect(!should_degrade_offer_on_agdc_failure(Reason::Agdc, true, false),
	       "cancel suppresses AGDC degraded offer");
	expect(!should_degrade_offer_on_agdc_failure(Reason::NoWrangler, false, true),
	       "GPU hang suppresses AGDC degraded offer");

	expect(should_keep_late_link(State::Failed, Reason::HoldTimeout, true, false, false),
	       "keep lateLinkOpen on HoldTimeout");
	expect(should_keep_late_link(State::Failed, Reason::AccelTimeout, true, false, false),
	       "keep lateLinkOpen on AccelTimeout");
	expect(should_keep_late_link(State::Failed, Reason::Agdc, true, false, false),
	       "keep lateLinkOpen on Agdc degradation");
	expect(should_keep_late_link(State::Failed, Reason::NoWrangler, true, false, false),
	       "keep lateLinkOpen on NoWrangler degradation");
	expect(!should_keep_late_link(State::Failed, Reason::Agdc, false, false, false),
	       "do not keep lateLinkOpen without active offer");
	expect(!should_keep_late_link(State::Failed, Reason::Agdc, true, true, false),
	       "do not keep lateLinkOpen when cancelled");
	expect(!should_keep_late_link(State::Failed, Reason::NoWrangler, true, false, true),
	       "do not keep lateLinkOpen when hung");
	expect(!should_keep_late_link(State::Failed, Reason::Stopped, true, false, false),
	       "do not keep lateLinkOpen on Stopped");
	expect(!should_keep_late_link(State::Armed, Reason::None, true, false, false),
	       "do not keep lateLinkOpen once Armed");

	// P0-2: Decoupled display_boot_enabled(dispLatchedOn, hasConsoleFb, hasDisplayCandidate)
	// and first-HPD late display promotion from ReadyHeadless.
	expect(display_boot_enabled(true, false, true),
	       "non-console/unlit-GOP GPU with DCN display candidate enables display boot");
	expect(display_boot_enabled(true, true, false),
	       "console GPU without explicit candidate flag still enables display boot");
	expect(!display_boot_enabled(true, false, false),
	       "truly headless GPU (no console, no display candidate) stays headless");
	expect(!display_boot_enabled(false, true, true),
	       "garnet-metal-disp=0 kill-switch overrides both console and display candidate");

	expect(should_promote_headless_on_hpd(true, false, false, false, false, State::ReadyHeadless),
	       "first HPD promotes ReadyHeadless when disp latch ON and healthy");
	expect(should_promote_headless_on_hpd(true, false, false, false, false, State::Failed),
	       "first HPD can promote Failed/late-link state when disp latch ON");
	expect(!should_promote_headless_on_hpd(false, false, false, false, false, State::ReadyHeadless),
	       "HPD promotion respects disp latch OFF kill-switch");
	expect(!should_promote_headless_on_hpd(true, true, false, false, false, State::ReadyHeadless),
	       "HPD promotion no-op when dispOn already true");
	expect(!should_promote_headless_on_hpd(true, false, true, false, false, State::ReadyHeadless),
	       "HPD promotion skipped when AGDC degraded");
	expect(!should_promote_headless_on_hpd(true, false, false, true, false, State::ReadyHeadless),
	       "HPD promotion blocked when cancelled");
	expect(!should_promote_headless_on_hpd(true, false, false, false, true, State::ReadyHeadless),
	       "HPD promotion blocked when GPU hung");
	expect(!should_promote_headless_on_hpd(true, false, false, false, false, State::Armed),
	       "HPD promotion no-op when already Armed");

	expect(link_admits_late(State::ReadyHeadless, false, true, false, false),
	       "link_admits_late admits ReadyHeadless once HPD re-opens lateLinkOpen");
	expect(!link_admits_late(State::ReadyHeadless, false, false, false, false),
	       "link_admits_late refuses ReadyHeadless when lateLinkOpen is closed");

	// P2: Boot-thread generation fencing.
	expect(!boot_thread_gen_current(0ull, 0ull), "generation 0 is never current");
	expect(!boot_thread_gen_current(0ull, 1ull), "thread gen 0 rejected");
	expect(boot_thread_gen_current(1ull, 1ull), "matching generation 1 is current");
	expect(!boot_thread_gen_current(1ull, 2ull), "stale thread gen 1 fenced by newer gen 2");
	expect(boot_thread_gen_current(42ull, 42ull), "matching generation 42 is current");
}

int main() {
	test_boot_default();
	test_precheck();
	test_step_fits_and_link_admits();
	test_tokens();
	test_release_once_race();
	test_probe_gate_and_headless_boot();
	test_agdc_transient_retry();
	test_v026_boot_robustness();
	std::printf("garnet_boot_seq_test: %d checks, %d failed\n", gRun, gFail);
	return gFail == 0 ? 0 : 1;
}
