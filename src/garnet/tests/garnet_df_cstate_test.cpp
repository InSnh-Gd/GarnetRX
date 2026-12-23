// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
#include <cstdio>

#include "garnet_df_cstate_pure.h"

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool cond, const char *msg) {
	++gRun;
	if (!cond) {
		++gFail;
		std::fprintf(stderr, "FAIL: %s\n", msg);
	}
}

} // namespace

int main() {
	using rdna4dfcstate::Action;
	using rdna4dfcstate::Client;
	using rdna4dfcstate::State;

	// 1. Nested scoped acquire/release sends Disallow once on 0->1 and Allow once on 1->0.
	{
		State st {};
		expect(!st.want_disallowed() && !st.hwDisallowed, "initial state allows DF C-state");

		expect(st.acquire_scoped() == Action::Disallow, "scoped 0->1 requests Disallow");
		st.commit_disallow();
		expect(st.scopedCount == 1u && st.hwDisallowed, "scoped count=1 and hwDisallowed=true");

		expect(st.acquire_scoped() == Action::None, "scoped 1->2 is no-op on SMU");
		expect(st.scopedCount == 2u, "scoped count=2");

		expect(st.release_scoped() == Action::None, "scoped 2->1 keeps DF C-state disallowed");
		expect(st.scopedCount == 1u && st.hwDisallowed, "still disallowed at count=1");

		expect(st.release_scoped() == Action::Allow, "scoped 1->0 requests Allow");
		st.commit_allow();
		expect(!st.want_disallowed() && !st.hwDisallowed && st.underflowCount == 0u,
		       "back to idle with zero underflows");
	}

	// 2. Failed acquire rollback and underflow protection.
	{
		State st {};
		expect(st.acquire_scoped() == Action::Disallow, "acquire requests Disallow");
		st.rollback_acquire_scoped();
		expect(st.scopedCount == 0u && !st.want_disallowed() && !st.hwDisallowed,
		       "rollback restores refcount=0 without leaking");

		expect(st.release_scoped() == Action::None, "release at 0 returns None");
		expect(st.scopedCount == 0u && st.underflowCount == 1u,
		       "underflow is counted and never wraps");
	}

	// 3. VCN + DCN modeset overlap: VCN idle never re-enables DF C-state during DCN modeset.
	{
		State st {};
		expect(st.set_client(Client::Vcn, true) == Action::Disallow, "VCN active disallows DF C-state");
		st.commit_disallow();

		expect(st.acquire_scoped() == Action::None, "DCN modeset overlaps VCN with zero redundant RPC");
		expect(st.set_client(Client::Vcn, false) == Action::None,
		       "VCN idle during active DCN modeset does NOT re-enable DF C-state");
		expect(st.hwDisallowed && st.want_disallowed(), "DF C-state remains disallowed for DCN modeset");

		expect(st.release_scoped() == Action::Allow, "DCN modeset completion re-enables DF C-state");
		st.commit_allow();
		expect(!st.hwDisallowed && !st.want_disallowed(), "idle after both release");
	}

	// 4. Multi-display persistent hold + VCN cycle + idempotency.
	{
		State st {};
		expect(st.set_client(Client::SecondaryDisplay, true) == Action::Disallow,
		       "secondary display activation disallows DF C-state");
		st.commit_disallow();
		expect(st.set_client(Client::SecondaryDisplay, true) == Action::None,
		       "duplicate secondary hold is idempotent");

		expect(st.set_client(Client::Vcn, true) == Action::None,
		       "VCN activation under multi-display hold skips redundant RPC");
		expect(st.set_client(Client::Vcn, false) == Action::None,
		       "VCN idle under active secondary display does NOT re-enable DF C-state");
		expect(st.set_client(Client::Vcn, false) == Action::None,
		       "duplicate VCN forceRestore release is idempotent");
		expect(st.hwDisallowed && st.want_disallowed(),
		       "secondary display hold survives VCN idle and duplicate releases");

		expect(st.set_client(Client::SecondaryDisplay, false) == Action::Allow,
		       "secondary display teardown re-enables DF C-state");
		st.commit_allow();
		expect(st.set_client(Client::SecondaryDisplay, false) == Action::None,
		       "duplicate secondary teardown release is safe no-op");
		expect(!st.hwDisallowed && !st.want_disallowed() && st.underflowCount == 0u,
		       "clean return to single-display idle");
	}

	// 5. S3 D3cold SMU POR reset and resume reapply.
	{
		State st {};
		expect(st.reapply_after_s3_resume() == Action::None,
		       "S3 resume with zero holders sends nothing");

		expect(st.set_client(Client::SecondaryDisplay, true) == Action::Disallow,
		       "hold secondary display before S3");
		st.commit_disallow();
		st.on_hw_reset();
		expect(!st.hwDisallowed && st.want_disallowed(),
		       "SMU reset clears hwDisallowed while preserving logical hold");

		expect(st.reapply_after_s3_resume() == Action::Disallow,
		       "S3 resume re-sends Disallow when holders exist");
		st.commit_disallow();
		expect(st.hwDisallowed, "hwDisallowed restored after S3 reapply");

		st.reset_all();
		expect(!st.want_disallowed() && !st.hwDisallowed && st.clientMask == 0u && st.scopedCount == 0u,
		       "reset_all clears all state");
	}

	// 6. Secondary bringup handoff: outer scoped guard -> nested prepare/bringup ->
	//    Client::SecondaryDisplay=true -> outer scoped release emits zero Allow bounce.
	{
		State st {};
		expect(st.acquire_scoped() == Action::Disallow, "outer candidate guard disallows DF C-state");
		st.commit_disallow();

		// Nested prepareForSecondaryDisplay DET shrink + bringup_route guards.
		expect(st.acquire_scoped() == Action::None, "nested prepareForSecondaryDisplay guard is no-op");
		expect(st.release_scoped() == Action::None, "prepareForSecondaryDisplay release keeps DF C-state disallowed");
		expect(st.acquire_scoped() == Action::None, "nested bringup_route guard is no-op");
		expect(st.release_scoped() == Action::None, "bringup_route release keeps DF C-state disallowed");

		// Commit gActiveSlots + sync_secondary_df_cstate_hold while outer guard is still held.
		expect(st.set_client(Client::SecondaryDisplay, true) == Action::None,
		       "SecondaryDisplay client hold takes over with zero redundant Disallow");
		expect(st.release_scoped() == Action::None,
		       "outer candidate guard release emits zero Allow bounce after SecondaryDisplay handoff");
		expect(st.hwDisallowed && st.want_disallowed() && st.scopedCount == 0u &&
		           st.clientMask == static_cast<uint32_t>(Client::SecondaryDisplay) &&
		           st.underflowCount == 0u,
		       "dual-display remains continuously DF C-state disallowed across handoff");
	}

	// 7. Secondary teardown + DET0 re-expand: outer teardown guard -> Client::SecondaryDisplay=false ->
	//    nested DET0 re-expand -> outer teardown release emits Allow ONLY after DET0 re-expand completes.
	{
		State st {};
		expect(st.set_client(Client::SecondaryDisplay, true) == Action::Disallow,
		       "dual-display active holds SecondaryDisplay");
		st.commit_disallow();

		expect(st.acquire_scoped() == Action::None, "outer teardown guard acquires with zero RPC");
		expect(st.acquire_scoped() == Action::None, "inner teardown_secondary_slots guard acquires with zero RPC");
		expect(st.set_client(Client::SecondaryDisplay, false) == Action::None,
		       "dropping SecondaryDisplay inside teardown does NOT emit Allow yet");
		expect(st.release_scoped() == Action::None,
		       "inner teardown_secondary_slots release keeps DF C-state disallowed for DET0 re-expand");

		// onSecondaryDisplayInactive -> configureDmlFams2AndDetLocked expands DET0 back up.
		expect(st.acquire_scoped() == Action::None, "nested DET0 re-expand guard acquires with zero RPC");
		expect(st.release_scoped() == Action::None,
		       "DET0 re-expand inner release still guarded by outer teardown scope");
		expect(st.hwDisallowed && st.want_disallowed(),
		       "DF C-state remains disallowed until teardown + DET0 re-expand finish");

		expect(st.release_scoped() == Action::Allow,
		       "outer teardown release emits Allow only after teardown and DET0 re-expand complete");
		st.commit_allow();
		expect(!st.hwDisallowed && !st.want_disallowed() && st.scopedCount == 0u &&
		           st.clientMask == 0u && st.underflowCount == 0u,
		       "clean return to single-display idle after teardown + DET0 re-expand");
	}

	std::printf("garnet_df_cstate_test: %d checks, %d failed\n", gRun, gFail);
	return gFail ? 1 : 0;
}
