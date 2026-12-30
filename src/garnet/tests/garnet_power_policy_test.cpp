#include "amd/garnet_power_policy_pure.h"
#include "amd/garnet_compute_power_pure.h"
#include "amd/garnet_vcn_control_pure.h"
#include "GarnetUserClientABI.h"

static_assert(static_cast<uint32_t>(kRDNA4SelReadConfig) == static_cast<uint32_t>(kGarnetUcReadConfig),
              "read config aliases selector 10");
static_assert(static_cast<uint32_t>(kRDNA4SelGetState) == static_cast<uint32_t>(kGarnetUcGetState),
              "get state aliases selector 11");
static_assert(static_cast<uint32_t>(kRDNA4SelReadDcnReg) == static_cast<uint32_t>(kGarnetUcReadDcnReg),
              "read dcn reg aliases selector 13");
static_assert(static_cast<uint32_t>(kRDNA4SelGetBootSnapshot) == static_cast<uint32_t>(kGarnetUcGetBootSnapshot),
              "get boot snapshot aliases selector 14");
static_assert(static_cast<uint32_t>(kRDNA4SelGetVramStats) == static_cast<uint32_t>(kGarnetUcGetVramStats),
              "get vram stats aliases selector 16");
static_assert(static_cast<uint32_t>(kRDNA4SelGetDisplayInfo) == static_cast<uint32_t>(kGarnetUcGetDisplayInfo),
              "get display info aliases selector 17");
static_assert(static_cast<uint32_t>(kRDNA4SelComputeTelemetry) == static_cast<uint32_t>(kGarnetUcGetComputeTelemetry),
              "compute telemetry aliases selector 18");
static_assert(static_cast<uint32_t>(kRDNA4SelGetS3Stats) == static_cast<uint32_t>(kGarnetUcGetS3Stats),
              "get s3 stats aliases selector 19");
static_assert(static_cast<uint32_t>(kRDNA4SelGetVcnStats) == static_cast<uint32_t>(kGarnetUcGetVcnStats),
              "get vcn stats aliases selector 20");
static_assert(static_cast<uint32_t>(kRDNA4SelComputeProfile) == static_cast<uint32_t>(kGarnetUcComputeProfile),
              "compute profile aliases selector 21");
static_assert(kRDNA4SelComputeTelemetry == 18, "compute telemetry selector is 18");
static_assert(kRDNA4SelComputeProfile == 21, "compute profile selector is 21");
static_assert(sizeof(RDNA4ComputeTelemetry) == 128, "RDNA4ComputeTelemetry is 128 B");

#include <cstdio>
#include <initializer_list>

namespace {
int gChecks = 0;
int gFail = 0;
void expect(bool cond, const char *msg) {
	++gChecks;
	if (!cond) {
		++gFail;
		std::printf("FAIL: %s\n", msg);
	}
}
}  // namespace

int main() {
	using namespace rdna4pwr;

	// Boot-arg latches
	expect(gfx_cg_enabled(false, 0u), "garnet-gfx-cg absent defaults ON");
	expect(gfx_cg_enabled(true, 1u), "garnet-gfx-cg=1 enables CG");
	expect(!gfx_cg_enabled(true, 0u), "garnet-gfx-cg=0 disables CG");

	expect(det0_expand_enabled(false, 0u), "garnet-det0 absent defaults ON");
	expect(!det0_expand_enabled(true, 0u), "garnet-det0=0 disables DET0 expansion");

	expect(!uclk_force_pin(false, 0u), "garnet-uclk-pin absent allows auto DET0-guarded unpin");
	expect(!uclk_force_pin(true, 0u), "garnet-uclk-pin=0 allows auto DET0-guarded unpin");
	expect(uclk_force_pin(true, 1u), "garnet-uclk-pin=1 forces UCLK pinned");

	expect(gfxoff_opt_in(false, 0u), "garnet-gfxoff absent defaults ON");
	expect(gfxoff_opt_in(false, 1u), "garnet-gfxoff absent with nonzero defaults ON");
	expect(!gfxoff_opt_in(true, 0u), "garnet-gfxoff=0 kill-switch disables GFXOFF");
	expect(gfxoff_opt_in(true, 1u), "garnet-gfxoff=1 keeps GFXOFF ON");
	expect(gfxoff_opt_in(true, 2u), "garnet-gfxoff nonzero keeps GFXOFF ON");

	expect(!idle_clamp_enabled(false, 0u), "garnet-idle-clamp absent defaults OFF (SMUPowerState::Auto)");
	expect(!idle_clamp_enabled(false, 1u), "garnet-idle-clamp absent ignores uninitialized value");
	expect(!idle_clamp_enabled(true, 0u), "garnet-idle-clamp=0 stays OFF (Auto)");
	expect(idle_clamp_enabled(true, 1u), "garnet-idle-clamp=1 clamps GFXCLK to Low");
	expect(idle_clamp_enabled(true, 2u), "garnet-idle-clamp nonzero opts into Low clamp");
	expect(fams2_enabled(false, 0u), "garnet-fams2 absent allows a verified DAL path");
	expect(!fams2_enabled(true, 0u), "garnet-fams2=0 disallows FAMS2");
	expect(mall_enabled(false, 0u), "garnet-mall absent allows SubVP MALL on verified DAL path");
	expect(mall_enabled(true, 1u), "garnet-mall=1 allows SubVP MALL");
	expect(!mall_enabled(true, 0u), "garnet-mall=0 disallows SubVP MALL");
	expect(!subvp_opt_in(false, 0u), "garnet-subvp absent defaults OFF");
	expect(!subvp_opt_in(true, 0u), "garnet-subvp=0 stays OFF");
	expect(subvp_opt_in(true, 1u), "garnet-subvp=1 opts into SubVP");
	expect(!subvp_mall_allowed(false, 0u, false, 0u), "SubVP MALL stays OFF by default without garnet-subvp=1");
	expect(!subvp_mall_allowed(false, 0u, true, 1u), "garnet-mall=1 alone does not enable SubVP without garnet-subvp=1");
	expect(subvp_mall_allowed(true, 1u, false, 0u), "garnet-subvp=1 enables SubVP MALL when garnet-mall is absent");
	expect(subvp_mall_allowed(true, 1u, true, 1u), "garnet-subvp=1 with garnet-mall=1 enables SubVP MALL");
	expect(!subvp_mall_allowed(true, 1u, true, 0u), "garnet-mall=0 kill-switch overrides garnet-subvp=1");
	expect(subvp_stage(false, 0u, false, 0u, false, 0u) == SubvpStage::kOff,
	       "SubVP stage defaults to kOff without boot-args");
	expect(subvp_stage(true, 1u, false, 0u, false, 0u) == SubvpStage::kOff,
	       "garnet-subvp=1 alone without garnet-subvp-stage defaults to kOff (fail-closed)");
	expect(subvp_stage(true, 1u, true, 0u, false, 0u) == SubvpStage::kOff,
	       "garnet-subvp-stage=0 selects kOff");
	expect(subvp_stage(true, 1u, true, 1u, false, 0u) == SubvpStage::kPhantomMmioOnly,
	       "garnet-subvp=1 garnet-subvp-stage=1 selects kPhantomMmioOnly");
	expect(subvp_stage(true, 1u, true, 2u, false, 0u) == SubvpStage::kFams2Config,
	       "garnet-subvp=1 garnet-subvp-stage=2 selects kFams2Config");
	expect(subvp_stage(true, 1u, true, 3u, false, 0u) == SubvpStage::kDalsmcCab,
	       "garnet-subvp=1 garnet-subvp-stage=3 selects kDalsmcCab");
	expect(subvp_stage(true, 1u, true, 4u, false, 0u) == SubvpStage::kFullUnpin,
	       "garnet-subvp=1 garnet-subvp-stage=4 selects kFullUnpin");
	expect(subvp_stage(true, 1u, true, 5u, false, 0u) == SubvpStage::kOff,
	       "out-of-range garnet-subvp-stage=5 fails closed to kOff");
	expect(subvp_stage(false, 0u, true, 4u, false, 0u) == SubvpStage::kOff,
	       "garnet-subvp-stage=4 without garnet-subvp=1 stays kOff");
	expect(subvp_stage(true, 1u, true, 4u, true, 0u) == SubvpStage::kOff,
	       "garnet-mall=0 kill-switch overrides garnet-subvp-stage=4 to kOff");

	expect(idle_dpm_enabled(false, 0u), "garnet-idle-dpm absent defaults ON");
	expect(idle_dpm_enabled(true, 1u), "garnet-idle-dpm=1 enables idle governor");
	expect(!idle_dpm_enabled(true, 0u), "garnet-idle-dpm=0 disables idle governor");

	// Activity-driven SMU GFXCLK idle governor state machine.
	{
		constexpr uint64_t kMs = 1000ULL * 1000ULL;
		static_assert(kIdleDpmTimeoutNs == 4000ULL * kMs, "idle-DPM quiet window is 4000 ms");
		static_assert(kIdleDpmLowMaxMhz == 600u, "idle-DPM Low soft GFXCLK ceiling is 600 MHz");
		static_assert(kIdleDpmBoostSubmits == 4u, "idle-DPM Low -> Auto boost threshold is 4 submits / 250 ms");
		static_assert(kIdleDpmKeepAutoSubmits == 3u, "idle-DPM Auto keep-alive threshold is 3 submits / 250 ms");

		IdleDpmGovernor gov {};
		gov.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, /*nowNs=*/1000ULL * kMs,
		         kIdleDpmTimeoutNs, /*graceNs=*/0ULL);
		expect(gov.active() && !gov.is_low(), "governor starts active in SMUPowerState::Auto");

		// Not idle long enough yet (1000 ms and 3999 ms < 4000 ms).
		expect(gov.on_tick(2000ULL * kMs, false) == IdleDpmAction::None,
		       "1000 ms idle stays in Auto (anti-thrash)");
		expect(gov.on_tick(4999ULL * kMs, false) == IdleDpmAction::None,
		       "3999 ms idle stays in Auto");

		// In-flight submission holds off Auto -> Low even well past 4000 ms.
		expect(gov.on_submit_begin(4999ULL * kMs) == IdleDpmAction::None,
		       "submit_begin while Auto emits zero SMU traffic (deduplicated)");
		expect(gov.on_tick(10000ULL * kMs, false) == IdleDpmAction::None,
		       "in-flight submission holds off idle drop past 4000 ms");
		gov.on_submit_end(10000ULL * kMs);
		expect(gov.on_tick(13999ULL * kMs, false) == IdleDpmAction::None,
		       "3999 ms after submit_end stays in Auto");

		// Unretired ring work (hwBusy) also holds off idle drop.
		expect(gov.on_tick(15000ULL * kMs, true) == IdleDpmAction::None,
		       "hwBusy refreshes idle clock and holds off Low");
		expect(gov.on_tick(18999ULL * kMs, false) == IdleDpmAction::None,
		       "3999 ms after hwBusy clears stays in Auto");

		// 4000 ms after last activity with zero in-flight work -> Auto -> Low.
		const IdleDpmAction dropAct = gov.on_tick(19000ULL * kMs, false);
		expect(dropAct == IdleDpmAction::SetLow, "4000 ms idle triggers Auto -> Low");
		// Failed SMU transition does not lie about state (allows clean retry).
		gov.commit(dropAct, false);
		expect(!gov.is_low() && gov.idleDropCount == 0u, "failed SetLow leaves state Auto for retry");
		expect(gov.on_tick(19250ULL * kMs, false) == IdleDpmAction::SetLow, "retry emits SetLow");
		gov.commit(IdleDpmAction::SetLow, true);
		expect(gov.is_low() && gov.idleDropCount == 1u, "committed SetLow enters Low state");

		// Repeated idle ticks while Low emit zero SMU traffic.
		expect(gov.on_tick(20000ULL * kMs, false) == IdleDpmAction::None,
		       "already Low emits no duplicate SetLow");
		expect(gov.on_tick(30000ULL * kMs, false) == IdleDpmAction::None,
		       "long idle stays silent in Low");

		// GPU submission while Low triggers Low -> Auto boost once (deduplicated).
		const IdleDpmAction boostAct = gov.on_activity(31000ULL * kMs);
		expect(boostAct == IdleDpmAction::SetAuto, "activity while Low requests Low -> Auto");
		gov.commit(boostAct, true);
		expect(!gov.is_low() && gov.boostCount == 1u, "committed SetAuto restores Auto");
		expect(gov.on_activity(31001ULL * kMs) == IdleDpmAction::None,
		       "subsequent frames while Auto emit zero SMU spam");
		expect(gov.on_activity(31002ULL * kMs) == IdleDpmAction::None,
		       "continuous submissions emit zero SMU spam");

		// Drop back to Low after another 4000 ms quiet window, then test submit_begin boost.
		expect(gov.on_tick(35001ULL * kMs, false) == IdleDpmAction::None,
		       "3999 ms in second quiet window still stays Auto");
		expect(gov.on_tick(35002ULL * kMs, false) == IdleDpmAction::SetLow,
		       "second 4000 ms idle window triggers SetLow");
		gov.commit(IdleDpmAction::SetLow, true);
		expect(gov.on_submit_begin(36000ULL * kMs) == IdleDpmAction::SetAuto,
		       "submit_begin while Low requests SetAuto");
		gov.commit(IdleDpmAction::SetAuto, true);
		gov.on_submit_end(36050ULL * kMs);
		expect(gov.inFlight == 0u && gov.boostCount == 2u && gov.idleDropCount == 2u,
		       "paired submit_begin/end tracks counts accurately");

		// Manual `garnettest power` override locks out governor permanently for the boot.
		gov.on_manual_override(IdleDpmGovernor::kStateAuto);
		expect(!gov.active(), "manual garnettest power locks out automatic governor");
		expect(gov.on_tick(99000ULL * kMs, false) == IdleDpmAction::None,
		       "manual override blocks Auto -> Low");
		gov.on_manual_override(IdleDpmGovernor::kStateLow);
		expect(gov.on_activity(100000ULL * kMs) == IdleDpmAction::None,
		       "manual Low override blocks Low -> Auto");
		expect(gov.on_tick(100100ULL * kMs, true) == IdleDpmAction::None,
		       "manual Low override stays locked even when hwBusy");

		// Kill-switch garnet-idle-dpm=0 disables governor completely.
		IdleDpmGovernor offGov {};
		offGov.init(/*dpmEnabled=*/false, /*clampEnabled=*/false, 0ULL);
		expect(!offGov.active() && !offGov.is_low(), "garnet-idle-dpm=0 stays inactive in Auto");
		expect(offGov.on_tick(10000ULL * kMs, false) == IdleDpmAction::None,
		       "garnet-idle-dpm=0 never drops to Low");

		// garnet-idle-clamp=1 bypasses governor completely (stays in Low).
		IdleDpmGovernor clampGov {};
		clampGov.init(/*dpmEnabled=*/true, /*clampEnabled=*/true, 0ULL);
		expect(!clampGov.active() && clampGov.is_low(), "garnet-idle-clamp=1 bypasses governor in Low");
		expect(clampGov.on_activity(5000ULL * kMs) == IdleDpmAction::None,
		       "garnet-idle-clamp=1 never boosts to Auto");
		expect(clampGov.on_tick(5000ULL * kMs, true) == IdleDpmAction::None,
		       "garnet-idle-clamp=1 stays clamped even when hwBusy");

		// Light desktop compositing hysteresis: < 3 submits/250 ms (< 12 Hz) drops Auto -> Low
		// after 4000 ms; >= 3 keeps Auto alive; >= 4 submits/250 ms (16 Hz) or 50 ms hwBusy boosts.
		IdleDpmGovernor deskGov {};
		deskGov.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, 1000ULL * kMs,
		             kIdleDpmTimeoutNs, /*graceNs=*/0ULL);
		// Sustained 12+ Hz (3 submits / 250 ms) keeps Auto alive indefinitely past 4000 ms.
		expect(deskGov.on_tick(3000ULL * kMs, false, kIdleDpmKeepAutoSubmits) == IdleDpmAction::None,
		       "3 submits/250ms keeps Auto alive");
		expect(deskGov.on_tick(5500ULL * kMs, false, kIdleDpmKeepAutoSubmits) == IdleDpmAction::None,
		       "sustained 12 Hz keeps Auto alive past 4000 ms");
		// Drop to sparse idle rate (2 submits / 250 ms = 8 Hz) -> drops to Low after 4000 ms.
		expect(deskGov.on_tick(6500ULL * kMs, false, 2u) == IdleDpmAction::None, "1000 ms light desktop still Auto");
		expect(deskGov.on_tick(9250ULL * kMs, false, 2u) == IdleDpmAction::None, "3750 ms light desktop still Auto");
		expect(deskGov.on_tick(9500ULL * kMs, false, 2u) == IdleDpmAction::SetLow,
		       "4000 ms of sparse desktop frames (< 3/250ms) drops Auto -> Low");
		deskGov.commit(IdleDpmAction::SetLow, true);
		expect(deskGov.is_low(), "light desktop entered Low");

		// While Low, 50 ms probe + 200 ms window with 3 submits (< 4) and !hwBusy stays in Low.
		uint32_t nextMs = 0u; bool resetWin = false;
		expect(deskGov.on_low_probe(9550ULL * kMs, false, 1u, &nextMs, &resetWin) == IdleDpmAction::None &&
		       nextMs == kIdleDpmWindowRemainMs && !resetWin,
		       "50 ms probe with 1 idle submit arms 200 ms window remainder");
		expect(deskGov.on_low_probe(9750ULL * kMs, false, 3u, &nextMs, &resetWin) == IdleDpmAction::None &&
		       nextMs == 0u && resetWin && deskGov.is_low(),
		       "250 ms window with 3 idle submits (< 4) resets and stays in Low");

		// Single heavy CB still running at 50 ms probe (hwBusy == true) boosts Low -> Auto.
		expect(deskGov.on_low_probe(10050ULL * kMs, true, 1u, &nextMs, &resetWin) == IdleDpmAction::SetAuto &&
		       resetWin,
		       "single heavy CB still busy at 50 ms probe boosts Low -> Auto");
		deskGov.commit(IdleDpmAction::SetAuto, true);
		expect(deskGov.on_tick(14049ULL * kMs, false, 2u) == IdleDpmAction::None,
		       "3999 ms after heavy CB finishes stays Auto");
		expect(deskGov.on_tick(14050ULL * kMs, false, 2u) == IdleDpmAction::SetLow,
		       "returns to Low 4000 ms after heavy CB finishes");
		deskGov.commit(IdleDpmAction::SetLow, true);

		// Interactive burst (>= 4 submits / 250 ms = 16 Hz) boosts Low -> Auto promptly.
		expect(deskGov.on_low_probe(14100ULL * kMs, false, kIdleDpmBoostSubmits, &nextMs, &resetWin) == IdleDpmAction::SetAuto &&
		       resetWin,
		       "burst >= 4 submits/250ms boosts Low -> Auto");
		deskGov.commit(IdleDpmAction::SetAuto, true);
		expect(!deskGov.is_low() && deskGov.boostCount == 2u && deskGov.idleDropCount == 2u,
		       "hysteresis boost/drop counters match");
	}

	// Post-ladder power-exit fail-safe policy.
	{
		// Pre-Stage-9 (!smuOnline): never touch SMU or GC power controls.
		const LadderPowerPlan preSmuFail = ladder_exit_power_plan(
		    /*ladderOk=*/false, /*smuOnline=*/false, /*rlcReady=*/true, /*sdma1Ready=*/true,
		    /*cgAllowed=*/true, /*idleClamp=*/true, /*idleDpmEnabled=*/true);
		expect(!preSmuFail.enableCg && !preSmuFail.cgIncludeSdma1 &&
		       !preSmuFail.forceLowClamp && !preSmuFail.startIdleDpm && !preSmuFail.allowGfxOff,
		       "pre-Stage-9 (!smuOnline) failure disables all post-ladder power actions");

		const LadderPowerPlan preSmuOk = ladder_exit_power_plan(
		    /*ladderOk=*/true, /*smuOnline=*/false, /*rlcReady=*/true, /*sdma1Ready=*/true,
		    /*cgAllowed=*/true, /*idleClamp=*/false, /*idleDpmEnabled=*/true);
		expect(!preSmuOk.enableCg && !preSmuOk.cgIncludeSdma1 &&
		       !preSmuOk.forceLowClamp && !preSmuOk.startIdleDpm && !preSmuOk.allowGfxOff,
		       "pre-Stage-9 (!smuOnline) partial ladder disables all post-ladder power actions");

		// Stage 10/11 failure (smuOnline && !rlcReady): force Low clamp even with kill-switches.
		const LadderPowerPlan stage10Default = ladder_exit_power_plan(
		    /*ladderOk=*/false, /*smuOnline=*/true, /*rlcReady=*/false, /*sdma1Ready=*/false,
		    /*cgAllowed=*/true, /*idleClamp=*/false, /*idleDpmEnabled=*/true);
		expect(!stage10Default.enableCg && !stage10Default.cgIncludeSdma1 &&
		       stage10Default.forceLowClamp && !stage10Default.startIdleDpm && !stage10Default.allowGfxOff,
		       "Stage 10/11 failure (!rlcReady) forces Low clamp without CG, idle-DPM, or GFXOFF");

		const LadderPowerPlan stage10KillSwitches = ladder_exit_power_plan(
		    /*ladderOk=*/false, /*smuOnline=*/true, /*rlcReady=*/false, /*sdma1Ready=*/true,
		    /*cgAllowed=*/false, /*idleClamp=*/false, /*idleDpmEnabled=*/false);
		expect(!stage10KillSwitches.enableCg && !stage10KillSwitches.cgIncludeSdma1 &&
		       stage10KillSwitches.forceLowClamp && !stage10KillSwitches.startIdleDpm &&
		       !stage10KillSwitches.allowGfxOff,
		       "Stage 10/11 failure forces Low clamp even when cgAllowed=false and idleDpmEnabled=false");

		// Stage 15 failure (rlcReady && !sdma1Ready): enable CG excluding SDMA1 and force Low clamp.
		const LadderPowerPlan stage15Fail = ladder_exit_power_plan(
		    /*ladderOk=*/false, /*smuOnline=*/true, /*rlcReady=*/true, /*sdma1Ready=*/false,
		    /*cgAllowed=*/true, /*idleClamp=*/false, /*idleDpmEnabled=*/true);
		expect(stage15Fail.enableCg && !stage15Fail.cgIncludeSdma1 &&
		       stage15Fail.forceLowClamp && !stage15Fail.startIdleDpm && !stage15Fail.allowGfxOff,
		       "Stage 15 failure enables CG without SDMA1, forces Low clamp, and blocks idle-DPM/GFXOFF");

		const LadderPowerPlan stage15FailNoCg = ladder_exit_power_plan(
		    /*ladderOk=*/false, /*smuOnline=*/true, /*rlcReady=*/true, /*sdma1Ready=*/false,
		    /*cgAllowed=*/false, /*idleClamp=*/false, /*idleDpmEnabled=*/false);
		expect(!stage15FailNoCg.enableCg && !stage15FailNoCg.cgIncludeSdma1 &&
		       stage15FailNoCg.forceLowClamp && !stage15FailNoCg.startIdleDpm && !stage15FailNoCg.allowGfxOff,
		       "Stage 15 failure with garnet-gfx-cg=0/idle-dpm=0 still forces Low clamp");

		// Stage 16/17 failure with confirmed SDMA1: CG includes SDMA1 and still forces Low clamp.
		const LadderPowerPlan stage16Fail = ladder_exit_power_plan(
		    /*ladderOk=*/false, /*smuOnline=*/true, /*rlcReady=*/true, /*sdma1Ready=*/true,
		    /*cgAllowed=*/true, /*idleClamp=*/false, /*idleDpmEnabled=*/true);
		expect(stage16Fail.enableCg && stage16Fail.cgIncludeSdma1 &&
		       stage16Fail.forceLowClamp && !stage16Fail.startIdleDpm && !stage16Fail.allowGfxOff,
		       "post-SDMA failure includes SDMA1 in CG, forces Low clamp, and blocks idle-DPM/GFXOFF");

		// Healthy partial Stage 14: CG without SDMA1 + idle-DPM active, no forced Low clamp.
		const LadderPowerPlan healthyStage14 = ladder_exit_power_plan(
		    /*ladderOk=*/true, /*smuOnline=*/true, /*rlcReady=*/true, /*sdma1Ready=*/false,
		    /*cgAllowed=*/true, /*idleClamp=*/false, /*idleDpmEnabled=*/true);
		expect(healthyStage14.enableCg && !healthyStage14.cgIncludeSdma1 &&
		       !healthyStage14.forceLowClamp && healthyStage14.startIdleDpm && healthyStage14.allowGfxOff,
		       "healthy partial Stage 14 enables CG without SDMA1 and starts idle-DPM");

		// Healthy Stage 17 matrix across idleClamp / idleDpmEnabled / cgAllowed.
		const LadderPowerPlan healthyDefault = ladder_exit_power_plan(
		    /*ladderOk=*/true, /*smuOnline=*/true, /*rlcReady=*/true, /*sdma1Ready=*/true,
		    /*cgAllowed=*/true, /*idleClamp=*/false, /*idleDpmEnabled=*/true);
		expect(healthyDefault.enableCg && healthyDefault.cgIncludeSdma1 &&
		       !healthyDefault.forceLowClamp && healthyDefault.startIdleDpm && healthyDefault.allowGfxOff,
		       "healthy Stage 17 default enables full CG, idle-DPM, and GFXOFF eligibility");

		const LadderPowerPlan healthyIdleClamp = ladder_exit_power_plan(
		    /*ladderOk=*/true, /*smuOnline=*/true, /*rlcReady=*/true, /*sdma1Ready=*/true,
		    /*cgAllowed=*/true, /*idleClamp=*/true, /*idleDpmEnabled=*/true);
		expect(healthyIdleClamp.enableCg && healthyIdleClamp.cgIncludeSdma1 &&
		       healthyIdleClamp.forceLowClamp && !healthyIdleClamp.startIdleDpm &&
		       healthyIdleClamp.allowGfxOff,
		       "healthy Stage 17 with idleClamp=true forces Low clamp and bypasses idle-DPM");

		const LadderPowerPlan healthyNoIdleDpm = ladder_exit_power_plan(
		    /*ladderOk=*/true, /*smuOnline=*/true, /*rlcReady=*/true, /*sdma1Ready=*/true,
		    /*cgAllowed=*/true, /*idleClamp=*/false, /*idleDpmEnabled=*/false);
		expect(healthyNoIdleDpm.enableCg && healthyNoIdleDpm.cgIncludeSdma1 &&
		       !healthyNoIdleDpm.forceLowClamp && !healthyNoIdleDpm.startIdleDpm &&
		       healthyNoIdleDpm.allowGfxOff,
		       "healthy Stage 17 with idleDpmEnabled=false keeps Auto without idle-DPM");

		const LadderPowerPlan healthyClampNoIdleDpm = ladder_exit_power_plan(
		    /*ladderOk=*/true, /*smuOnline=*/true, /*rlcReady=*/true, /*sdma1Ready=*/true,
		    /*cgAllowed=*/true, /*idleClamp=*/true, /*idleDpmEnabled=*/false);
		expect(healthyClampNoIdleDpm.enableCg && healthyClampNoIdleDpm.cgIncludeSdma1 &&
		       healthyClampNoIdleDpm.forceLowClamp && !healthyClampNoIdleDpm.startIdleDpm &&
		       healthyClampNoIdleDpm.allowGfxOff,
		       "healthy Stage 17 with idleClamp=true and idleDpmEnabled=false forces Low clamp");

		const LadderPowerPlan healthyNoCg = ladder_exit_power_plan(
		    /*ladderOk=*/true, /*smuOnline=*/true, /*rlcReady=*/true, /*sdma1Ready=*/true,
		    /*cgAllowed=*/false, /*idleClamp=*/false, /*idleDpmEnabled=*/true);
		expect(!healthyNoCg.enableCg && !healthyNoCg.cgIncludeSdma1 &&
		       !healthyNoCg.forceLowClamp && healthyNoCg.startIdleDpm && healthyNoCg.allowGfxOff,
		       "healthy Stage 17 with garnet-gfx-cg=0 disables CG and SDMA1 CG");
	}

	// Default Navi 44 reset values -> upstream GFX12 gated values
	expect(gfx12_cgtt_mgcg_override(0x000007FFu, true) == 0x00000040u,
	       "RLC_CGTT_MGCG_OVERRIDE 0x7FF -> 0x40 (all upstream GFX12 overrides cleared, MGLS untouched)");
	expect(gfx12_cgtt_mgcg_override(0x00000040u, false) == 0x00000767u,
	       "RLC_CGTT_MGCG_OVERRIDE disable restores MGCG/FGCG/PerfClk overrides");
	expect(gfx12_cgcg_cgls_ctrl(0x0001003Cu, true) == 0x0000363Fu,
	       "RLC_CGCG_CGLS_CTRL 0x1003C -> 0x363F (CGCG+CGLS enabled, threshold 0x36, delay 0x0F)");
	expect(gfx12_cgcg_cgls_ctrl(0x9000363Fu, true) == 0x9000363Fu,
	       "RLC_CGCG_CGLS_CTRL preserves upper control bits [31:27]");
	expect(gfx12_cgcg_cgls_ctrl(0x9000363Fu, false) == 0x9000363Cu,
	       "RLC_CGCG_CGLS_CTRL disable clears CGCG_EN & CGLS_EN only");
	expect(gfx12_cgcg_cgls_ctrl(0x0000003Cu, true) == 0x0000363Fu,
	       "RLC_CGCG_CGLS_CTRL_3D 0x3C -> 0x363F");
	expect(gfx12_cp_rb_wptr_poll_cntl(0u) == 0x00900100u,
	       "CP_RB_WPTR_POLL_CNTL sets IDLE_POLL_COUNT=0x90 POLL_FREQUENCY=0x100");
	expect(gfx12_cp_int_cntl_idle(0x04000000u, true) == 0x043C0000u,
	       "CP_INT_CNTL sets bits 18..21 while preserving TIME_STAMP_INT_ENABLE");
	expect(gfx12_cp_int_cntl_idle(0x043C0000u, false) == 0x04000000u,
	       "CP_INT_CNTL disable clears only bits 18..21");
	expect(gfx12_sdma_rlc_cgcg_ctrl(0x00010000u, true) == 0x00010002u,
	       "SDMA*_RLC_CGCG_CTRL sets CGCG_INT_ENABLE bit 1");
	expect(gfx12_sdma_rlc_cgcg_ctrl(0x00010002u, false) == 0x00010000u,
	       "SDMA*_RLC_CGCG_CTRL disable clears bit 1");

	// Upstream GFX12 64-bit doorbell alignment and CP range containment:
	// GFX ring0 (qword 0x8b -> dword 0x116 -> byte 0x458) must sit inside CP_RB_DOORBELL_RANGE [0x458..0x7f8];
	// MEC rings (0x03..0x0a) and MES pipes (0x0b, 0x0c) must be even 8-byte-aligned slots inside CP_MEC_DOORBELL_RANGE [0x000..0x450].
	{
		const uint32_t rbLo  = gfx12_cp_doorbell_range_reg(0x08Bu);
		const uint32_t rbHi  = gfx12_cp_doorbell_range_reg(0x0FFu);
		const uint32_t mecLo = gfx12_cp_doorbell_range_reg(0x000u);
		const uint32_t mecHi = gfx12_cp_doorbell_range_reg(0x08Au);
		const uint32_t gfxDw = gfx12_doorbell_dword_index(0x08Bu);
		const uint32_t mec0Dw = gfx12_doorbell_dword_index(0x003u);
		const uint32_t mes0Dw = gfx12_doorbell_dword_index(0x00Bu);
		const uint32_t mes1Dw = gfx12_doorbell_dword_index(0x00Cu);
		expect(rbLo == 0x0458u && rbHi == 0x07F8u && mecLo == 0x0000u && mecHi == 0x0450u,
		       "CP_{RB,MEC}_DOORBELL_RANGE registers match upstream byte offsets");
		expect((gfxDw & 1u) == 0u && gfxDw == 0x0116u &&
		       (gfxDw << 2) >= rbLo && (gfxDw << 2) <= rbHi && (gfxDw << 2) > mecHi,
		       "GFX ring0 doorbell is 8-byte aligned inside CP_RB_DOORBELL_RANGE and outside MEC range");
		expect((mec0Dw & 1u) == 0u && mec0Dw == 0x0006u && (mec0Dw << 2) >= mecLo && (mec0Dw << 2) <= mecHi,
		       "MEC ring0 doorbell is 8-byte aligned inside CP_MEC_DOORBELL_RANGE");
		expect((mes0Dw & 1u) == 0u && (mes1Dw & 1u) == 0u && mes0Dw == 0x0016u && mes1Dw == 0x0018u &&
		       (mes1Dw - mes0Dw) == 2u && (mes0Dw << 2) >= mecLo && (mes1Dw << 2) <= mecHi,
		       "MES SCHED/KIQ doorbells are 8-byte aligned, 8 bytes apart, inside CP_MEC_DOORBELL_RANGE");
	}

	// Mode-aware UCLK unpin timing margin policy (non-FAMS2 requires >= 600 us VBLANK).
	static_assert(kUclkUnpinMinVblankUs == 600u, "non-FAMS2 UCLK unpin floor is 600 us");
	const uint32_t det1080p60 = det0_buffer_us(kDet0ExpandedBytes, 1920u, 2200u, 148500000ULL);
	const uint32_t vb1080p60  = vblank_us(1080u, 1125u, 2200u, 148500000ULL);
	expect(det1080p60 >= 1100u, "1080p@60Hz 576 KiB DET0 exceeds 250 us floor");
	expect(vb1080p60 >= 660u && vb1080p60 <= 670u, "1080p@60Hz VBLANK is ~666 us (>= 600 us)");
	expect(uclk_unpin_safe_for_mode(false, true, false, det1080p60, vb1080p60),
	       "1080p@60Hz non-DSC with 576 KiB DET0 and >= 600 us VBLANK is safe to unpin UCLK");
	expect(!uclk_unpin_safe_for_mode(true, true, false, det1080p60, vb1080p60),
	       "garnet-uclk-pin=1 blocks UCLK unpin even on >= 600 us VBLANK");
	expect(!uclk_unpin_safe_for_mode(false, false, false, det1080p60, vb1080p60),
	       "unexpanded DET0 blocks UCLK unpin");
	expect(!uclk_unpin_safe_for_mode(false, true, true, det1080p60, vb1080p60),
	       "DSC always forces UCLK pinned without FAMS2 proof even with >= 600 us VBLANK");

	// Exact non-FAMS2 VBLANK floor boundaries: 462 us and 599 us hold UCLK; 600 us allows unpin.
	expect(!uclk_unpin_safe_for_mode(false, true, false, kUclkUnpinMinDetBufUs, 462u),
	       "462 us VBLANK without FAMS2 proof holds UCLK pinned");
	expect(!uclk_unpin_safe_for_mode(false, true, false, kUclkUnpinMinDetBufUs, 599u),
	       "599 us VBLANK without FAMS2 proof holds UCLK pinned");
	expect(uclk_unpin_safe_for_mode(false, true, false, kUclkUnpinMinDetBufUs, 600u),
	       "600 us VBLANK with >= 250 us DET0 allows UCLK unpin");

	const uint32_t det4k60 = det0_buffer_us(kDet0ExpandedBytes, 3840u, 4000u, 533250000ULL);
	const uint32_t vb4k60  = vblank_us(2160u, 2222u, 4000u, 533250000ULL);
	expect(det4k60 >= 280u && det4k60 <= 295u, "4K@60Hz 576 KiB DET0 holds ~288 us");
	expect(vb4k60 >= 460u && vb4k60 <= 470u, "4K@60Hz VBLANK is ~465 us (< 600 us)");
	expect(!uclk_unpin_safe_for_mode(false, true, false, det4k60, vb4k60),
	       "4K@60Hz (~465 us VBLANK) holds UCLK pinned without FAMS2 proof");

	const uint32_t detHighHz = det0_buffer_us(kDet0ExpandedBytes, 3840u, 4000u, 1479000000ULL);
	const uint32_t vbHighHz  = vblank_us(2160u, 2200u, 4000u, 1479000000ULL);
	expect(detHighHz >= 100u && detHighHz <= 110u, "high-refresh DSC 576 KiB DET0 holds only ~103 us");
	expect(vbHighHz >= 105u && vbHighHz <= 112u, "high-refresh DSC VBLANK is only ~108 us");
	expect(!uclk_unpin_safe_for_mode(false, true, true, detHighHz, vbHighHz),
	       "high-refresh DSC stays pinned at top UCLK without FAMS2 proof");
	Fams2ModeProof proof {};
	expect(!uclk_unpin_safe_for_mode(false, true, true, detHighHz, vbHighHz, proof),
	       "without DAL/DML/FAMS2 proof, DSC stays pinned");
	proof = {true, true, true, true, true, 0x41u, 7u, 7u, false};
	expect(uclk_unpin_safe_for_mode(false, false, true, detHighHz, vbHighHz, proof),
	       "confirmed FAMS2/MALL permits DSC even without non-FAMS2 timing margins");
	expect(uclk_unpin_safe_for_mode(false, true, false, det4k60, vb4k60, proof),
	       "confirmed FAMS2/MALL permits 465 us non-DSC UCLK unpin");
	expect(uclk_unpin_safe_for_mode(false, true, false, kUclkUnpinMinDetBufUs, 462u, proof),
	       "confirmed FAMS2/MALL permits 462 us non-DSC UCLK unpin");
	expect(uclk_unpin_safe_for_mode(false, false, false, 0u, 0u, proof),
	       "confirmed FAMS2/MALL does not require a single expanded DET pipe");
	expect(!uclk_unpin_safe_for_mode(true, false, true, detHighHz, vbHighHz, proof),
	       "forced UCLK pin overrides confirmed hardware programming");
	for (bool Fams2ModeProof::*field : {&Fams2ModeProof::allowed, &Fams2ModeProof::dalActive,
	                                    &Fams2ModeProof::dmlPstateSupported,
	                                    &Fams2ModeProof::configCompleted, &Fams2ModeProof::mallProgrammed}) {
		Fams2ModeProof incomplete = proof;
		incomplete.*field = false;
		expect(!uclk_unpin_safe_for_mode(false, true, true, detHighHz, vbHighHz, incomplete),
		       "missing any FAMS2 dependency prevents a framebuffer UCLK floor change");
	}
	Fams2ModeProof stale = proof;
	stale.liveModeGeneration = 8u;
	expect(!uclk_unpin_safe_for_mode(false, true, true, detHighHz, vbHighHz, stale), "stale config keeps UCLK pinned");
	stale.liveModeGeneration = stale.configGeneration = 0u;
	expect(!uclk_unpin_safe_for_mode(false, true, true, detHighHz, vbHighHz, stale), "no active mode binding keeps UCLK pinned");
	proof.fwVersion = 21u;
	expect(!uclk_unpin_safe_for_mode(false, true, true, detHighHz, vbHighHz, proof), "decimal 21 is not the firmware's packed version");
	proof.fwVersion = 0x41u;
	proof.underflowLatched = true;
	expect(!uclk_unpin_safe_for_mode(false, true, false, det1080p60, vb1080p60, proof),
	       "an underflow overrides even the >= 600 us non-FAMS2 timing-margin fallback");

	const uint32_t det4k120 = det0_buffer_us(kDet0ExpandedBytes, 3840u, 4000u, 1066500000ULL);
	const uint32_t vb4k120  = vblank_us(2160u, 2222u, 4000u, 1066500000ULL);
	expect(!uclk_unpin_safe_for_mode(false, true, false, det4k120, vb4k120),
	       "4K@120Hz stays pinned (DET0 ~144 us, VBLANK ~232 us)");

	const uint32_t det1440p120 = det0_buffer_us(kDet0ExpandedBytes, 2560u, 2720u, 497750000ULL);
	const uint32_t vb1440p120  = vblank_us(1440u, 1525u, 2720u, 497750000ULL);
	expect(!uclk_unpin_safe_for_mode(false, true, false, det1440p120, vb1440p120),
	       "1440p@120Hz (~464 us VBLANK < 600 us) keeps UCLK pinned without FAMS2 proof");

	const uint32_t det1440p144 = det0_buffer_us(kDet0ExpandedBytes, 2560u, 2720u, 580000000ULL);
	const uint32_t vb1440p144  = vblank_us(1440u, 1481u, 2720u, 580000000ULL);
	expect(!uclk_unpin_safe_for_mode(false, true, false, det1440p144, vb1440p144),
	       "1440p@144Hz short VBLANK (~192 us) keeps UCLK pinned");

	// Degenerate / overflow bounds fail closed (return 0 -> keep pinned).
	expect(det0_buffer_us(0u, 3840u, 4000u, 533250000ULL) == 0u, "zero DET fails closed");
	expect(det0_buffer_us(kDet0ExpandedBytes, 3840u, 3000u, 533250000ULL) == 0u, "hTotal < hActive fails closed");
	expect(det0_buffer_us(kDet0ExpandedBytes, 3840u, 4000u, 0ULL) == 0u, "zero pixel clock fails closed");
	expect(vblank_us(2160u, 2160u, 4000u, 533250000ULL) == 0u, "zero vblank fails closed");
	expect(vblank_us(2160u, 2222u, 4000u, 0ULL) == 0u, "zero pixel clock vblank fails closed");

	// Idle-DPM heavy submit classification: {GFX=0, COMPUTE=1, VCN=2} x {ws, app}.
	{
		constexpr uint32_t kIpGfx = 0u, kIpCompute = 1u, kIpVcn = 2u;
		expect(!idle_dpm_submit_heavy(kIpGfx, true), "WS GFX submit stays light");
		expect(idle_dpm_submit_heavy(kIpGfx, false), "app GFX submit is heavy");
		expect(idle_dpm_submit_heavy(kIpCompute, true), "WS COMPUTE submit is heavy");
		expect(idle_dpm_submit_heavy(kIpCompute, false), "app COMPUTE submit is heavy");
		expect(!idle_dpm_submit_heavy(kIpVcn, true), "WS VCN submit stays light");
		expect(idle_dpm_submit_heavy(kIpVcn, false), "app VCN submit is heavy");

		constexpr uint64_t kMs = 1000ULL * 1000ULL;
		IdleDpmGovernor gov {};
		gov.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, 1000ULL * kMs,
		         kIdleDpmTimeoutNs, /*graceNs=*/0ULL);
		expect(gov.on_tick(4999ULL * kMs, false) == IdleDpmAction::None, "3999 ms idle stays Auto");
		expect(gov.on_tick(5000ULL * kMs, false) == IdleDpmAction::SetLow, "4000 ms idle enters Low");
		gov.commit(IdleDpmAction::SetLow, true);

		// Low -> single WS GFX submit stays Low with the 50 ms / 200 ms probe armed.
		expect(!idle_dpm_submit_heavy(kIpGfx, true), "WS GFX takes light path");
		uint32_t nextMs = 0u;
		bool resetWin = false;
		expect(gov.on_low_probe(5050ULL * kMs, false, 1u, &nextMs, &resetWin) == IdleDpmAction::None &&
		       nextMs == kIdleDpmWindowRemainMs && !resetWin && gov.is_low(),
		       "Low -> single WS GFX submit stays Low with probe armed");

		// Low -> single app GFX submit takes heavy path and requests SetAuto immediately.
		expect(idle_dpm_submit_heavy(kIpGfx, false), "app GFX takes heavy path");
		const IdleDpmAction appBoost = gov.on_activity(5100ULL * kMs);
		expect(appBoost == IdleDpmAction::SetAuto, "Low -> single app GFX submit requests SetAuto");
		gov.commit(appBoost, true);
		expect(!gov.is_low(), "committed app GFX boost leaves Low");

		// Sustained low-cadence heavy submits (e.g. 1 Hz compute/app GFX) refresh
		// lastActiveNs via heavy path and stay in Auto past 4000 ms, whereas
		// misclassified light submits (< 3 / 250 ms) clamp to Low at 4000 ms.
		IdleDpmGovernor heavyKeep {};
		heavyKeep.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, 1000ULL * kMs,
		               kIdleDpmTimeoutNs, /*graceNs=*/0ULL);
		IdleDpmGovernor lightClamp {};
		lightClamp.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, 1000ULL * kMs,
		                kIdleDpmTimeoutNs, /*graceNs=*/0ULL);
		bool heavyDropped = false;
		bool lightDropped = false;
		for (uint64_t step = 1u; step <= 8u; ++step) {
			const uint64_t now = (1000ULL + step * 1000ULL) * kMs;
			if (idle_dpm_submit_heavy(kIpCompute, false)) {
				(void)heavyKeep.on_activity(now);
			}
			if (heavyKeep.on_tick(now, false, 1u) == IdleDpmAction::SetLow) {
				heavyDropped = true;
			}
			const IdleDpmAction la = lightClamp.on_tick(now, false, 1u);
			if (la == IdleDpmAction::SetLow) {
				lightClamp.commit(la, true);
				lightDropped = true;
			}
		}
		expect(!heavyDropped && !heavyKeep.is_low(),
		       "1 Hz heavy compute/app submits refresh idle clock and never clamp to Low");
		expect(lightDropped && lightClamp.is_low(),
		       "1 Hz light submits without heavy activity refresh clamp to Low after 4000 ms");

		// SMU AverageGfxActivity-aware classification & governor:
		// 30 FPS low-duty non-WS GFX (<= 15%) stays light and settles into Low,
		// while real GPU load (> 15%) or explicit compute stays in/boosts to Auto.
		static_assert(kIdleDpmLowActivityMaxPct == 15u, "low-activity idle-DPM ceiling is 15%");
		expect(!idle_dpm_submit_heavy(kIpGfx, false, 0u), "app GFX at 0% SMU activity stays light");
		expect(!idle_dpm_submit_heavy(kIpGfx, false, 2u), "30 FPS app GFX at 2% SMU activity stays light");
		expect(!idle_dpm_submit_heavy(kIpGfx, false, 15u), "app GFX at 15% boundary stays light");
		expect(idle_dpm_submit_heavy(kIpGfx, false, 16u), "app GFX at 16% SMU activity is heavy");
		expect(idle_dpm_submit_heavy(kIpGfx, false, 85u), "heavy app GFX at 85% SMU activity is heavy");
		expect(idle_dpm_submit_heavy(kIpGfx, false, kIdleDpmUnknownActivityPct),
		       "app GFX with unknown SMU activity falls back to heavy");
		expect(idle_dpm_submit_heavy(kIpCompute, false, 0u),
		       "explicit COMPUTE submit is always heavy even at 0% SMU activity");
		expect(idle_dpm_submit_heavy(kIpCompute, true, 0u),
		       "WS COMPUTE submit is always heavy even at 0% SMU activity");
		expect(!idle_dpm_submit_heavy(kIpGfx, true, 90u),
		       "WS GFX submit stays light regardless of SMU activity");

		IdleDpmGovernor actGov {};
		actGov.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, 1000ULL * kMs,
		            kIdleDpmTimeoutNs, /*graceNs=*/0ULL);
		// Continuous 30 FPS desktop app (~23 submits / 250 ms, SMU activity 2%, occasional hwBusy):
		// must NOT indefinitely block Auto -> Low.
		for (uint64_t step = 1u; step <= 15u; ++step) {
			const uint64_t now = (1000ULL + step * 250ULL) * kMs;
			expect(actGov.on_tick(now, /*hwBusy=*/true, /*sampledSubmits=*/23u,
			                      /*gfxActivityPct=*/2u, /*computeBusy=*/false) == IdleDpmAction::None,
			       "low-duty 30 FPS app before 4000 ms stays Auto");
		}
		const IdleDpmAction lowAct = actGov.on_tick(5000ULL * kMs, /*hwBusy=*/true, /*sampledSubmits=*/23u,
		                                            /*gfxActivityPct=*/2u, /*computeBusy=*/false);
		expect(lowAct == IdleDpmAction::SetLow,
		       "low-duty 30 FPS app (2% SMU activity, 23 submits/250ms) enters Low after 4000 ms");
		actGov.commit(lowAct, true);
		expect(actGov.is_low(), "low-duty 30 FPS app committed Low");

		// While Low, 30 FPS low-duty submits (<= 15%, even with 37 submits/250ms and hwBusy=true)
		// stay in Low across 50 ms and 200 ms probes.
		uint32_t probeMs = 0u;
		bool probeReset = false;
		expect(actGov.on_low_probe(5050ULL * kMs, true, 12u, &probeMs, &probeReset, 2u, false) == IdleDpmAction::None &&
		       probeMs == kIdleDpmWindowRemainMs && !probeReset && actGov.is_low(),
		       "50 ms Low probe with 2% SMU activity stays Low");
		expect(actGov.on_low_probe(5250ULL * kMs, true, 37u, &probeMs, &probeReset, 15u, false) == IdleDpmAction::None &&
		       probeMs == 0u && probeReset && actGov.is_low(),
		       "200 ms Low probe at 15% SMU activity stays Low");

		// Real GPU load (16% SMU activity) boosts Low -> Auto immediately on probe.
		expect(actGov.on_low_probe(5550ULL * kMs, false, 2u, &probeMs, &probeReset, 16u, false) == IdleDpmAction::SetAuto &&
		       probeReset,
		       "Low probe at 16% SMU activity immediately boosts Low -> Auto");
		actGov.commit(IdleDpmAction::SetAuto, true);
		expect(!actGov.is_low(), "committed real-load boost enters Auto");

		// Real GPU load (> 15%) holds Auto past 4000 ms, then drops back to Low once idle.
		expect(actGov.on_tick(10000ULL * kMs, false, 1u, 65u, false) == IdleDpmAction::None,
		       "65% SMU activity keeps Auto alive past 4000 ms");
		expect(actGov.on_tick(14000ULL * kMs, false, 0u, 1u, false) == IdleDpmAction::SetLow,
		       "return to 1% activity drops back to Low after 4000 ms");
		actGov.commit(IdleDpmAction::SetLow, true);

		// Explicit compute queue busy boosts Low -> Auto immediately even when SMU activity == 0%.
		expect(actGov.on_low_probe(14050ULL * kMs, true, 0u, &probeMs, &probeReset, 0u, true) == IdleDpmAction::SetAuto &&
		       probeReset,
		       "explicit computeBusy boosts Low -> Auto immediately even at 0% SMU activity");
		actGov.commit(IdleDpmAction::SetAuto, true);
		expect(actGov.on_tick(20000ULL * kMs, false, 0u, 0u, true) == IdleDpmAction::None,
		       "explicit computeBusy holds Auto past 4000 ms even at 0% SMU activity");

		// Low-probe SMU cache freshness bound: < 50 ms probe window and >= probeArmNs so a
		// pre-burst telemetry sample never stalls a heavy GFX burst at 600 MHz.
		static_assert(kIdleDpmProbeActRefreshNs < static_cast<uint64_t>(kIdleDpmBusyProbeMs) * kMs,
		              "Low-probe SMU activity refresh window must be strictly shorter than 50 ms probe");
		const uint64_t tBurst = 10000ULL * kMs;
		const uint64_t tProbe = tBurst + static_cast<uint64_t>(kIdleDpmBusyProbeMs) * kMs;
		expect(!idle_dpm_activity_cache_fresh(tBurst - 100ULL * kMs, tProbe, kIdleDpmProbeActRefreshNs, tBurst),
		       "pre-burst 100 ms-old telemetry sample is stale at 50 ms Low probe");
		expect(!idle_dpm_activity_cache_fresh(tBurst - 5ULL * kMs, tBurst + 30ULL * kMs,
		                                      kIdleDpmProbeActRefreshNs, tBurst),
		       "pre-burst sample younger than 40 ms is still rejected by minFreshNs=probeArmNs");
		expect(idle_dpm_activity_cache_fresh(tProbe - 10ULL * kMs, tProbe, kIdleDpmProbeActRefreshNs, tBurst),
		       "post-burst sample within 40 ms is reused without redundant SMU RPC");
		expect(!idle_dpm_activity_cache_fresh(tBurst, tProbe, kIdleDpmProbeActRefreshNs, tBurst),
		       "50 ms-old sample exceeds 40 ms Low-probe refresh bound");

		// High-refresh WindowServer interactive UI animations (>= 18 WS submits / 250 ms)
		// hold Auto and boost out of Low even when SMU AverageGfxActivity <= 15%, while
		// static desktop and 30 FPS idle (~15 WS submits / 250 ms) still settle into Low.
		static_assert(kIdleDpmWsAnimSubmits == 18u,
		              "interactive WindowServer animation threshold is 18 submits / 250 ms");
		expect(!idle_dpm_light_burst_boost(/*lightSubmits=*/30u, /*wsSubmits=*/15u, /*cachedAct=*/2u),
		       "30 FPS idle (15 WS submits/250ms, 2% act) stays on Low probe");
		expect(!idle_dpm_light_burst_boost(/*lightSubmits=*/17u, /*wsSubmits=*/17u, /*cachedAct=*/15u),
		       "17 WS submits/250ms at 15% act stays below animation boost threshold");
		expect(idle_dpm_light_burst_boost(/*lightSubmits=*/18u, /*wsSubmits=*/18u, /*cachedAct=*/2u),
		       "18 WS submits/250ms immediately boosts Low -> Auto despite 2% cached activity");
		expect(idle_dpm_light_burst_boost(/*lightSubmits=*/4u, /*wsSubmits=*/2u, kIdleDpmUnknownActivityPct),
		       "unknown SMU activity preserves 4-submit fallback boost");

		IdleDpmGovernor uiGov {};
		uiGov.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, 1000ULL * kMs,
		           kIdleDpmTimeoutNs, /*graceNs=*/0ULL);
		// Sustained 60-160 Hz UI animation (18..80 WS submits / 250 ms) at 8-15% SMU activity
		// must NEVER drop Auto -> Low mid-animation.
		for (uint64_t step = 1u; step <= 24u; ++step) {
			const uint64_t now = (1000ULL + step * 250ULL) * kMs;
			const uint32_t wsSub = (step & 1u) ? 18u : 80u;
			const uint32_t actPct = (step & 1u) ? 8u : 15u;
			expect(uiGov.on_tick(now, /*hwBusy=*/false, /*sampledSubmits=*/wsSub,
			                     actPct, /*computeBusy=*/false, /*wsSubmits=*/wsSub) == IdleDpmAction::None,
			       "active high-Hz WS UI animation holds Auto despite <= 15% SMU activity");
		}
		// Dropping to 30 FPS idle (~15 WS submits / 250 ms, 23 total light submits, 2% act)
		// drops Auto -> Low after the 4000 ms quiet window.
		const uint64_t tAnimEnd = 7000ULL * kMs;
		for (uint64_t step = 1u; step <= 15u; ++step) {
			const uint64_t now = tAnimEnd + step * 250ULL * kMs;
			expect(uiGov.on_tick(now, true, 23u, 2u, false, /*wsSubmits=*/15u) == IdleDpmAction::None,
			       "30 FPS idle before 4000 ms stays Auto");
		}
		const IdleDpmAction uiDrop =
		    uiGov.on_tick(tAnimEnd + 4000ULL * kMs, true, 23u, 2u, false, /*wsSubmits=*/15u);
		expect(uiDrop == IdleDpmAction::SetLow,
		       "30 FPS idle (15 WS submits/250ms, 2% act) enters Low after 4000 ms");
		uiGov.commit(uiDrop, true);
		expect(uiGov.is_low(), "uiGov committed Low after 30 FPS idle");

		// While Low, 30 FPS idle (15 WS submits) stays Low across probes, while a high-Hz UI
		// animation burst (>= 18 WS submits) boosts immediately even at 6% SMU activity.
		expect(uiGov.on_low_probe(tAnimEnd + 4050ULL * kMs, true, 12u, &probeMs, &probeReset,
		                          6u, false, /*wsSubmits=*/8u) == IdleDpmAction::None &&
		       probeMs == kIdleDpmWindowRemainMs && !probeReset && uiGov.is_low(),
		       "Low 50 ms probe with 8 WS submits and 6% act arms remainder");
		expect(uiGov.on_low_probe(tAnimEnd + 4250ULL * kMs, true, 37u, &probeMs, &probeReset,
		                          15u, false, /*wsSubmits=*/15u) == IdleDpmAction::None &&
		       probeMs == 0u && probeReset && uiGov.is_low(),
		       "Low 200 ms probe with 15 WS submits and 15% act stays Low");
		expect(uiGov.on_low_probe(tAnimEnd + 4300ULL * kMs, false, 18u, &probeMs, &probeReset,
		                          6u, false, /*wsSubmits=*/18u) == IdleDpmAction::SetAuto &&
		       probeReset,
		       "Low probe with >= 18 WS submits boosts Low -> Auto even at 6% SMU activity");
		uiGov.commit(IdleDpmAction::SetAuto, true);
		expect(!uiGov.is_low(), "uiGov restored Auto on high-Hz WS animation");
	}

	// SMU COMPUTE workload (0x20) + DS_GFXCLK guard state machine.
	{
		using namespace rdna4cpw;
		constexpr auto no_vr_or_stray_compute = []() constexpr -> bool {
			constexpr uint32_t reqs[] = {0u, 0x01u, 0x08u, 0x09u, 0x10u, 0x11u, 0x19u, 0x20u, 0x29u, 0x30u, 0xFFFFFFFFu};
			for (uint32_t r : reqs) {
				const uint32_t idle = compose(r, false);
				const uint32_t comp = compose(r, true);
				if ((idle & kWorkloadVr) != 0u || (comp & kWorkloadVr) != 0u) return false;
				if ((idle & kWorkloadCompute) != 0u) return false;
				if (idle == 0u || (comp & kWorkloadCompute) == 0u) return false;
			}
			return true;
		};
		static_assert(no_vr_or_stray_compute(),
		              "compose() must never set VR (0x10), never leak COMPUTE (0x20) when inactive, and never emit 0");
		static_assert(compose(0u, false) == 0x01u, "default idle mask is 0x01");
		static_assert(compose(0u, true) == 0x21u, "default compute mask is 0x21");
		static_assert(compose(0x01u, false) == 0x01u, "explicit default idle mask is 0x01");
		static_assert(compose(0x01u, true) == 0x21u, "explicit default compute mask is 0x21");
		static_assert(compose(0x09u, false) == 0x09u, "video idle mask is 0x09");
		static_assert(compose(0x09u, true) == 0x29u, "video + compute mask is 0x29");
		static_assert(compose(0x29u, false) == 0x09u, "video request cannot leak COMPUTE bit when inactive");
		static_assert(compose(0x30u, false) == 0x01u, "VR+COMPUTE-only request falls back to DEFAULT when inactive");

		// Lease expiry boundary (kLeaseNs = 5 s: kLeaseNs - 1 active, kLeaseNs expired) and force modes.
		static_assert(kLeaseNs == 5000000000ull, "compute-power anti-thrash lease is 5 s");
		static_assert(kGfxComputeMinActivityPct == 60u, "GFX compute-workload SMU activity threshold is 60%");
		static_assert(initial_mode(true) == Mode::ForceOff, "idle-clamp initializes compute_power to ForceOff");
		static_assert(initial_mode(false) == Mode::Auto, "normal boot initializes compute_power to Auto");
		const uint64_t t0 = 5000000000ull;
		expect(!want_active(Mode::Auto, t0, 0ull, false, false), "Auto inactive with no KCQ timestamp and idle ring");
		expect(!want_active(Mode::Auto, t0, 0ull, false, true),
		       "Auto stays inactive on stray ringBusy when not already active");
		expect(want_active(Mode::Auto, t0, 0ull, true, true),
		       "Auto holds active lease while ring is busy");
		expect(want_active(Mode::Auto, t0 - 1ull, t0, false, false),
		       "Auto stays active if concurrent submit stamped newer ts");
		expect(want_active(Mode::Auto, t0 + kLeaseNs - 1ull, t0, false, false), "Auto active at kLeaseNs - 1");
		expect(!want_active(Mode::Auto, t0 + kLeaseNs, t0, false, false), "Auto expires at exact kLeaseNs");
		expect(want_active(Mode::Auto, t0 + kLeaseNs, t0, true, true),
		       "Auto stays active past kLeaseNs while already active and ringBusy");
		expect(want_active(Mode::ForceOn, t0 + kLeaseNs * 10ull, 0ull, false, false), "ForceOn is always active");
		expect(!want_active(Mode::ForceOff, t0, t0, true, true), "ForceOff is always inactive");

		// Sustained non-WS GFX gating: sporadic UI/resize bursts stay DEFAULT; sustained load enters COMPUTE.
		{
			constexpr uint64_t kMs = 1000000ull;
			State s {};
			// Sporadic UI submits (< kGfxSustainedSubmits) never enter COMPUTE and clear pending state.
			observe_gfx(s, 1000ull * kMs + 250ull * kMs, 1000ull * kMs, kGfxSustainedSubmits - 1u, false);
			expect(s.lastKcqNs == 0ull && s.gfxStreak == 0u && !gfx_pending(s),
			       "sub-threshold UI submits do not advance streak or enter COMPUTE");

			// Stray WindowServer ringBusy with zero app-GFX submits never seeds a window or streak.
			observe_gfx(s, 1500ull * kMs, 0ull, 0u, true);
			expect(s.lastKcqNs == 0ull && s.gfxStreak == 0u && !gfx_pending(s),
			       "stray ringBusy without app-GFX submits stays idle");

			// Short 2-window resize burst (< kGfxEnterWindows = 3) resets cleanly with zero COMPUTE entry.
			observe_gfx(s, 2250ull * kMs, 2000ull * kMs, 10u, false);
			expect(s.gfxStreak == 1u && s.lastKcqNs == 0ull && gfx_pending(s), "window 1 arms streak=1");
			observe_gfx(s, 2500ull * kMs, 0ull, 10u, false);
			expect(s.gfxStreak == 2u && s.lastKcqNs == 0ull && gfx_pending(s), "window 2 arms streak=2");
			observe_gfx(s, 2750ull * kMs, 0ull, 0u, false);
			expect(s.gfxStreak == 0u && s.lastKcqNs == 0ull && !gfx_pending(s),
			       "quiet tick after 2-window burst clears streak without entering COMPUTE");

			// Early spurious tick (< kGfxWindowNs) accumulates submits without breaking or double-counting streak.
			observe_gfx(s, 3250ull * kMs, 3000ull * kMs, kGfxSustainedSubmits, false);
			expect(s.gfxStreak == 1u && s.lastKcqNs == 0ull, "sustained window 1");
			observe_gfx(s, 3260ull * kMs, 0ull, 0u, false); // 10 ms early tick with 0 submits
			expect(s.gfxStreak == 1u && s.lastKcqNs == 0ull, "10 ms early tick preserves streak");
			observe_gfx(s, 3500ull * kMs, 0ull, kGfxSustainedSubmits, false);
			expect(s.gfxStreak == 2u && s.lastKcqNs == 0ull, "sustained window 2 after early tick");
			observe_gfx(s, 3750ull * kMs, 0ull, kGfxSustainedSubmits, false);
			expect(s.gfxStreak == kGfxEnterWindows && s.lastKcqNs == 3750ull * kMs,
			       "3 consecutive sustained windows qualify for COMPUTE entry");
			expect(want_active(s.mode, 3750ull * kMs, s.lastKcqNs, s.active, false),
			       "want_active becomes true on sustained window 3");
			s.active = true;

			// While active, 1 Hz sparse UI submit does NOT refresh lease; sustained burst refreshes immediately.
			observe_gfx(s, 4000ull * kMs, 0ull, 1u, false);
			expect(s.lastKcqNs == 3750ull * kMs && s.gfxStreak == 0u,
			       "sparse 1-submit UI tick while active does not extend lease");
			observe_gfx(s, 6250ull * kMs, 6000ull * kMs, kGfxSustainedSubmits, false);
			expect(s.lastKcqNs == 6250ull * kMs,
			       "resumed sustained GFX while active immediately refreshes lease");

			// Single long heavy GFX draw (1 submit + continuous ringBusy across 3 windows) qualifies too.
			State heavy {};
			observe_gfx(heavy, 1250ull * kMs, 1000ull * kMs, 1u, true);
			observe_gfx(heavy, 1500ull * kMs, 0ull, 0u, true);
			expect(heavy.gfxStreak == 2u && heavy.lastKcqNs == 0ull, "long busy draw builds streak");
			observe_gfx(heavy, 1750ull * kMs, 0ull, 0u, true);
			expect(heavy.gfxStreak == kGfxEnterWindows && heavy.lastKcqNs == 1750ull * kMs,
			       "long busy draw qualifies on window 3");

			// SMU AverageGfxActivity gating: benign 30 FPS app (23 submits/250ms, < 2% or 59% SMU activity)
			// must NEVER latch COMPUTE workload or disable DS_GFXCLK.
			State light30 {};
			light30.ds = DsState::Enabled;
			for (uint64_t w = 1u; w <= 12u; ++w) {
				const uint64_t now = (1000ull + w * 250ull) * kMs;
				const uint32_t actPct = (w <= 6u) ? 2u : 59u;
				observe_gfx(light30, now, now - 250ull * kMs, 23u, /*ringBusy=*/true, actPct);
				const bool want = want_active(light30.mode, now, light30.lastKcqNs, light30.active, false);
				const Plan p = plan(light30, want);
				expect(!want && light30.gfxStreak == 0u && light30.lastKcqNs == 0ull &&
				       !p.sendMask && p.ds == 0 && light30.ds == DsState::Enabled,
				       "30 FPS low-utilization GFX (< 60% SMU activity) never enters COMPUTE or disables DS_GFXCLK");
			}

			// Sustained heavy GFX (>= 60% SMU activity across 3 windows) enters COMPUTE and suppresses DS_GFXCLK,
			// including a single long draw (1 submit + 95% SMU activity across 3 windows).
			State heavyAct {};
			heavyAct.ds = DsState::Enabled;
			observe_gfx(heavyAct, 1250ull * kMs, 1000ull * kMs, 1u, /*ringBusy=*/false, 95u);
			expect(heavyAct.gfxStreak == 1u && heavyAct.lastKcqNs == 0ull, "heavy SMU activity window 1");
			observe_gfx(heavyAct, 1500ull * kMs, 0ull, 0u, /*ringBusy=*/false, 60u);
			expect(heavyAct.gfxStreak == 2u && heavyAct.lastKcqNs == 0ull, "heavy SMU activity window 2 at 60% boundary");
			observe_gfx(heavyAct, 1750ull * kMs, 0ull, 0u, /*ringBusy=*/false, 85u);
			expect(heavyAct.gfxStreak == kGfxEnterWindows && heavyAct.lastKcqNs == 1750ull * kMs &&
			       want_active(heavyAct.mode, 1750ull * kMs, heavyAct.lastKcqNs, heavyAct.active, false),
			       "3 consecutive windows >= 60% SMU activity enter COMPUTE");
			const Plan pHeavy = plan(heavyAct, true);
			expect(pHeavy.sendMask && pHeavy.mask == 0x21u && pHeavy.ds == -1,
			       "heavy GFX COMPUTE entry requests 0x21 and disables DS_GFXCLK");
		}

		// DS_GFXCLK Unsupported stays completely silent on enter and leave.
		{
			State s {};
			s.ds = DsState::Unsupported;
			const Plan pOn = plan(s, true);
			expect(pOn.sendMask && pOn.mask == 0x21u && pOn.ds == 0, "Unsupported DS stays silent on compute enter");
			commit(s, pOn, true, true);
			expect(s.active && s.applied == 0x21u && !s.dirty && s.ds == DsState::Unsupported,
			       "Unsupported DS enter commit");
			const Plan pIdle = plan(s, true);
			expect(!pIdle.sendMask && pIdle.ds == 0, "steady active compute emits zero SMU messages");
			const Plan pOff = plan(s, false);
			expect(pOff.sendMask && pOff.mask == 0x01u && pOff.ds == 0, "Unsupported DS stays silent on compute leave");
			commit(s, pOff, true, true);
			expect(!s.active && s.applied == 0x01u && s.ds == DsState::Unsupported, "Unsupported DS leave commit");
		}

		// Enabled -> Suppressed -> Enabled round trip, with video mask composition.
		{
			State s {};
			s.ds = DsState::Enabled;
			s.videoReq = 0x09u;
			const Plan pOn = plan(s, true);
			expect(pOn.sendMask && pOn.mask == 0x29u && pOn.ds == -1,
			       "Enabled DS requests disable (-1) and video+compute mask 0x29");
			commit(s, pOn, true, true);
			expect(s.active && s.applied == 0x29u && !s.dirty && s.ds == DsState::Suppressed,
			       "Enabled -> Suppressed committed");
			const Plan pOff = plan(s, false);
			expect(pOff.sendMask && pOff.mask == 0x09u && pOff.ds == +1,
			       "Suppressed DS requests re-enable (+1) and restores video mask 0x09");
			commit(s, pOff, true, true);
			expect(!s.active && s.applied == 0x09u && !s.dirty && s.ds == DsState::Enabled,
			       "Suppressed -> Enabled committed");
		}

		// Mask failure sets dirty and skips suppressing DS; DS failure latches CtlFailed with no retry storm.
		{
			State s {};
			s.ds = DsState::Enabled;
			const Plan pFailMask = plan(s, true);
			commit(s, pFailMask, /*maskOk=*/false, /*dsOk=*/true);
			expect(s.dirty && !s.active && s.applied == 0x01u && s.ds == DsState::Enabled,
			       "mask failure keeps dirty=true and leaves DS Enabled");

			const Plan pFailDs = plan(s, true);
			expect(pFailDs.sendMask && pFailDs.mask == 0x21u && pFailDs.ds == -1, "dirty mask retries plan");
			commit(s, pFailDs, /*maskOk=*/true, /*dsOk=*/false);
			expect(!s.dirty && s.active && s.applied == 0x21u && s.ds == DsState::CtlFailed,
			       "DS disable failure latches CtlFailed while keeping active mask");

			const Plan pNoRetry = plan(s, true);
			expect(!pNoRetry.sendMask && pNoRetry.ds == 0, "CtlFailed stops DS retry storm while active");
			const Plan pLeave = plan(s, false);
			expect(pLeave.sendMask && pLeave.mask == 0x01u && pLeave.ds == 0,
			       "CtlFailed stays silent on DS when leaving compute");
			commit(s, pLeave, true, true);
			expect(!s.active && s.ds == DsState::CtlFailed, "CtlFailed persists across leave");
		}

		// on_resume re-dirties and resets Suppressed -> Enabled, preserving Unsupported and CtlFailed.
		{
			State s {};
			s.ds = DsState::Suppressed;
			s.active = true;
			s.applied = 0x21u;
			s.dirty = false;
			on_resume(s);
			expect(s.dirty && s.ds == DsState::Enabled, "on_resume re-dirties and restores Suppressed -> Enabled");
			const Plan pAfter = plan(s, true);
			expect(pAfter.sendMask && pAfter.mask == 0x21u && pAfter.ds == -1,
			       "post-resume plan re-sends mask and re-suppresses DS");

			State sUnsup {};
			sUnsup.ds = DsState::Unsupported;
			on_resume(sUnsup);
			expect(sUnsup.dirty && sUnsup.ds == DsState::Unsupported, "on_resume preserves Unsupported");

			State sFail {};
			sFail.ds = DsState::CtlFailed;
			on_resume(sFail);
			expect(sFail.dirty && sFail.ds == DsState::CtlFailed, "on_resume preserves CtlFailed");
		}

		// VCN active decode lifecycle stays decoupled from COMPUTE workload and DS_GFXCLK suppression.
		{
			constexpr uint32_t kIpGfx = 0u, kIpCompute = 1u, kIpVcn = 2u;
			static_assert(should_note_compute_submit(kIpCompute, false, false),
			              "non-video COMPUTE submit triggers compute power");
			static_assert(should_note_compute_submit(kIpCompute, true, false),
			              "WindowServer COMPUTE submit triggers compute power");
			static_assert(should_note_compute_submit(kIpGfx, false, false),
			              "non-video app GFX submit feeds sustained-GFX compute gate");
			static_assert(!should_note_compute_submit(kIpGfx, true, false),
			              "WindowServer GFX composition never feeds compute gate");
			static_assert(!should_note_compute_submit(kIpVcn, false, false),
			              "VCN submit never triggers compute power");
			static_assert(!should_note_compute_submit(kIpVcn, false, true),
			              "active VCN session VCN submit never triggers compute power");
			static_assert(!should_note_compute_submit(kIpCompute, false, true),
			              "VCN session detile COMPUTE copy stays decoupled from COMPUTE GFXCLK boost");
			static_assert(!should_note_compute_submit(kIpGfx, false, true),
			              "VCN session GFX transfer stays decoupled from COMPUTE GFXCLK boost");

			constexpr uint64_t kMs = 1000000ull;
			State s {};
			s.ds = DsState::Enabled;
			garnet_vcn_perf_hint_state_t ph {};
			garnet_vcn_perf_hint_init(&ph);
			ph.queried_dclk0_mhz = 1600u;

			// VCN powers up: disallow DF C-state, raise DCLK0 floor, request VIDEO workload mask.
			const auto phUp = garnet_vcn_perf_hint_plan(&ph, /*anyActive=*/1, /*suspended=*/0, /*forceRestore=*/0);
			expect(phUp.send_df_cstate == 1u && phUp.df_cstate_allow == 0u &&
			       phUp.send_dclk0_min == 1u && phUp.dclk0_min_mhz == 1600u,
			       "VCN active requests DF C-state disallow and DCLK0 floor");
			garnet_vcn_perf_hint_commit(&ph, phUp, 1, 1);

			s.videoReq = GARNET_SMU_WORKLOAD_VIDEO;
			const Plan pVid = plan(s, want_active(s.mode, 1000ull * kMs, s.lastKcqNs, s.active, /*ringBusy=*/true));
			expect(pVid.sendMask && pVid.mask == GARNET_SMU_WORKLOAD_VIDEO &&
			       (pVid.mask & kWorkloadCompute) == 0u && pVid.ds == 0,
			       "VCN active sets 0x09 without COMPUTE bit or DS_GFXCLK suppression");
			commit(s, pVid, true, true);

			// 1) Pure 4K60 VCN decode + continuous WindowServer presentation (ringBusy=true,
			// 0 app-GFX submits since VCN and VCN-session detile blits are filtered out).
			for (uint64_t tick = 1; tick <= 12; ++tick) {
				const uint64_t now = (1000ull + tick * 250ull) * kMs;
				observe_gfx(s, now, 0ull, 0u, /*ringBusy=*/true);
				const bool want = want_active(s.mode, now, s.lastKcqNs, s.active, /*ringBusy=*/true);
				const Plan p = plan(s, want);
				expect(!want && !p.sendMask && p.ds == 0 &&
				       s.applied == GARNET_SMU_WORKLOAD_VIDEO &&
				       (s.applied & kWorkloadCompute) == 0u &&
				       s.ds == DsState::Enabled,
				       "active VCN decode with continuous WindowServer ringBusy never enters COMPUTE");
			}

			// 2) Sporadic player UI redraws (2 submits/window, short <1 ms frames -> ringBusy=false)
			// during active 4K60 decode stay strictly in VIDEO 0x09 without COMPUTE boost.
			for (uint64_t tick = 13; tick <= 20; ++tick) {
				const uint64_t now = (1000ull + tick * 250ull) * kMs;
				const uint32_t uiSubmits = (tick % 2u == 0u) ? 2u : 0u;
				observe_gfx(s, now, uiSubmits ? now - 250ull * kMs : 0ull, uiSubmits, /*ringBusy=*/false);
				const bool want = want_active(s.mode, now, s.lastKcqNs, s.active, /*ringBusy=*/false);
				const Plan p = plan(s, want);
				expect(!want && !p.sendMask && p.ds == 0 &&
				       s.applied == GARNET_SMU_WORKLOAD_VIDEO &&
				       (s.applied & kWorkloadCompute) == 0u &&
				       s.ds == DsState::Enabled,
				       "active VCN decode with sporadic UI redraws never enters COMPUTE or suppresses DS_GFXCLK");
			}

			// VCN power-down restores DCLK0=0, DF C-state allow=1, and DEFAULT workload mask 0x01.
			const auto phDown = garnet_vcn_perf_hint_plan(&ph, /*anyActive=*/0, /*suspended=*/0, /*forceRestore=*/0);
			expect(phDown.send_df_cstate == 1u && phDown.df_cstate_allow == 1u &&
			       phDown.send_dclk0_min == 1u && phDown.dclk0_min_mhz == 0u,
			       "VCN idle restores DF C-state allow=1 and releases DCLK0 floor");
			garnet_vcn_perf_hint_commit(&ph, phDown, 1, 1);

			s.videoReq = GARNET_SMU_WORKLOAD_DEFAULT;
			const Plan pIdle = plan(s, want_active(s.mode, 7000ull * kMs, s.lastKcqNs, s.active, false));
			expect(pIdle.sendMask && pIdle.mask == kWorkloadDefault && pIdle.ds == 0,
			       "VCN idle restores DEFAULT 0x01 without touching DS_GFXCLK");
			commit(s, pIdle, true, true);
		}
	}

	// Idle-DPM 15 s boot/resume grace window.
	{
		constexpr uint64_t kMs = 1000ULL * 1000ULL;
		const uint64_t tStart = 2000ULL * kMs;
		static_assert(IdleDpmGovernor::kBootGraceNs == 15000ULL * kMs, "default boot grace is 15 s");

		// Pure idle holds Auto through start + 14.999 s and allows SetLow at exact start + 15.000 s.
		IdleDpmGovernor gov {};
		gov.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, tStart);
		expect(gov.active() && !gov.is_low() && gov.graceUntilNs == tStart + IdleDpmGovernor::kBootGraceNs,
		       "default init arms 15 s boot grace in Auto");
		expect(gov.on_tick(tStart + 4000ULL * kMs, false) == IdleDpmAction::None,
		       "4 s idle during boot grace stays Auto");
		expect(gov.on_tick(tStart + 14999ULL * kMs, false, 2u) == IdleDpmAction::None,
		       "14.999 s idle during boot grace stays Auto");
		expect(gov.on_tick(tStart + 15000ULL * kMs, false) == IdleDpmAction::SetLow,
		       "exact 15 s mark allows SetLow when idle >= 4 s");
		gov.commit(IdleDpmAction::SetLow, true);
		expect(gov.is_low() && gov.idleDropCount == 1u, "post-grace SetLow commits normally");

		// Activity near grace end delays SetLow to max(start + 15 s, lastActive + 4 s).
		IdleDpmGovernor lateAct {};
		lateAct.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, tStart);
		expect(lateAct.on_activity(tStart + 14500ULL * kMs) == IdleDpmAction::None,
		       "activity during grace refreshes lastActive without SMU traffic");
		expect(lateAct.on_tick(tStart + 15000ULL * kMs, false) == IdleDpmAction::None,
		       "at start + 15 s, recent activity still holds Auto");
		expect(lateAct.on_tick(tStart + 18499ULL * kMs, false) == IdleDpmAction::None,
		       "at lastActive + 3999 ms, Auto still held");
		expect(lateAct.on_tick(tStart + 18500ULL * kMs, false) == IdleDpmAction::SetLow,
		       "at max(start + 15 s, lastActive + 4 s), SetLow fires");

		// idleClamp starts in Low regardless of grace.
		IdleDpmGovernor clampGov {};
		clampGov.init(/*dpmEnabled=*/true, /*clampEnabled=*/true, tStart);
		expect(!clampGov.active() && clampGov.is_low(),
		       "idleClamp starts in Low regardless of default 15 s grace");
		expect(clampGov.on_tick(tStart + 4000ULL * kMs, true) == IdleDpmAction::None,
		       "idleClamp stays clamped during grace window");

		// manualOverride stays authoritative during and after grace.
		IdleDpmGovernor manGov {};
		manGov.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, tStart);
		manGov.on_manual_override(IdleDpmGovernor::kStateLow);
		expect(!manGov.active() && manGov.is_low(), "manual Low override takes effect during grace");
		expect(manGov.on_activity(tStart + 5000ULL * kMs) == IdleDpmAction::None,
		       "manual Low override blocks boosts during grace");
		manGov.on_manual_override(IdleDpmGovernor::kStateAuto);
		expect(manGov.on_tick(tStart + 30000ULL * kMs, false) == IdleDpmAction::None,
		       "manual Auto override blocks SetLow past grace");

		// graceNs = 0 reproduces pre-grace steady-state drop at start + 4 s.
		IdleDpmGovernor zeroGrace {};
		zeroGrace.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, tStart, kIdleDpmTimeoutNs, 0ULL);
		expect(zeroGrace.on_tick(tStart + 3999ULL * kMs, false) == IdleDpmAction::None,
		       "grace=0 holds Auto at 3999 ms");
		expect(zeroGrace.on_tick(tStart + 4000ULL * kMs, false) == IdleDpmAction::SetLow,
		       "grace=0 allows SetLow at 4000 ms");

		// Saturating addition avoids wrap-around near UINT64_MAX.
		IdleDpmGovernor satGov {};
		satGov.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, UINT64_MAX - 100ULL);
		expect(satGov.graceUntilNs == UINT64_MAX, "graceUntilNs saturates on uint64_t overflow");
	}

	// A user queue is kicked by a doorbell write, so only the check that runs while Low can lift the limit.
	{
		constexpr uint64_t kMs = 1000ULL * 1000ULL;
		constexpr UmqWatchHint quiet = idle_dpm_umq_watch(UmqActivity::None, true);
		expect(!quiet.note && !quiet.heavy && !quiet.compute, "quiet user queues leave Low alone");
		constexpr UmqWatchHint compBlip = idle_dpm_umq_watch(UmqActivity::Compute, false);
		expect(!compBlip.note && !compBlip.heavy && !compBlip.compute,
		       "compute user-queue work seen only once leaves Low alone");
		constexpr UmqWatchHint gfxBlip = idle_dpm_umq_watch(UmqActivity::Gfx, false);
		expect(!gfxBlip.note && !gfxBlip.heavy && !gfxBlip.compute,
		       "GFX user-queue work seen only once leaves Low alone");
		constexpr UmqWatchHint comp = idle_dpm_umq_watch(UmqActivity::Compute, true);
		expect(comp.note && comp.heavy && comp.compute,
		       "confirmed user-queue compute wakes directly and notifies compute profile");
		constexpr UmqWatchHint gfx = idle_dpm_umq_watch(UmqActivity::Gfx, true);
		expect(gfx.note && gfx.heavy && !gfx.compute,
		       "confirmed sustained user-queue GFX wakes directly without stale-cache probe delay");

		IdleDpmGovernor gov {};
		gov.init(/*dpmEnabled=*/true, /*clampEnabled=*/false, 1000ULL * kMs, kIdleDpmTimeoutNs, /*graceNs=*/0ULL);
		gov.commit(gov.on_tick(5000ULL * kMs, false), true);
		expect(gov.is_low(), "idle governor is Low before the user-queue kick");
		if (comp.heavy) gov.commit(gov.on_activity((5000ULL + kIdleDpmUmqWatchMs + kIdleDpmUmqConfirmMs) * kMs), true);
		expect(!gov.is_low(), "the second check after a compute user-queue kick lifts the clock limit");

		gov.commit(gov.on_tick(10000ULL * kMs, false), true);
		expect(gov.is_low(), "idle governor returns to Low before GFX user-queue kick");
		if (gfx.heavy) gov.commit(gov.on_activity((10000ULL + kIdleDpmUmqWatchMs + kIdleDpmUmqConfirmMs) * kMs), true);
		expect(!gov.is_low(), "the second check after a sustained GFX user-queue kick lifts the clock limit");
		expect(kIdleDpmUmqWatchMs + kIdleDpmUmqConfirmMs <= 25u,
		       "sustained user-queue work waits at most 25 ms for the full clock");
	}

	// CP_STAT idle check under active vs halted MES (bit 31 stays set while MES runs).
	{
		static_assert(kCpStatMesBusyBit == 0x80000000u, "CP_STAT MES busy bit is bit 31");
		static_assert(cp_stat_is_idle(0x00000000u, false), "CP_STAT=0 is idle with MES halted");
		static_assert(cp_stat_is_idle(0x00000000u, true), "CP_STAT=0 is idle with MES active");
		static_assert(cp_stat_is_idle(0x80000000u, true), "CP_STAT bit 31 alone is idle while MES is active");
		static_assert(!cp_stat_is_idle(0x80000000u, false), "CP_STAT bit 31 alone is busy when MES is halted");
		static_assert(!cp_stat_is_idle(0x80000001u, true), "CP_STAT low busy bit stays busy with MES active");
		static_assert(!cp_stat_is_idle(0x80000001u, false), "CP_STAT low busy bit stays busy with MES halted");
		static_assert(!cp_stat_is_idle(0x00000001u, true), "CP_STAT bit 0 alone is busy with MES active");
		static_assert(!cp_stat_is_idle(0xFFFFFFFFu, true), "CP_STAT 0xFFFFFFFF fails closed as busy");
		expect(cp_stat_is_idle(0x80000000u, true), "runtime CP_STAT 0x80000000 idle iff MES active");
		expect(!cp_stat_is_idle(0x80000000u, false), "runtime CP_STAT 0x80000000 busy when MES halted");
		expect(!cp_stat_is_idle(0x80000001u, true), "runtime CP_STAT 0x80000001 busy even with MES active");
	}

	std::printf("garnet_power_policy_test: %d checks, %d failed\n", gChecks, gFail);
	return gFail ? 1 : 0;
}
