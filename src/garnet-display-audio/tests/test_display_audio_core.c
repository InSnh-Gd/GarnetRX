// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

#include "../garnet_display_audio_core.h"
#include "../garnet_display_audio_eld_pure.h"

#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef GARNET_TEST_WRAP_ALLOC
static _Atomic uint64_t g_alloc_trap_active = 0u;
static _Atomic uint64_t g_alloc_trap_hits = 0u;

extern void *__real_malloc(size_t size);
extern void *__real_calloc(size_t nmemb, size_t size);
extern void *__real_realloc(void *ptr, size_t size);
extern void __real_free(void *ptr);

void *__wrap_malloc(size_t size) {
	if (atomic_load_explicit(&g_alloc_trap_active, memory_order_relaxed) != 0u) {
		atomic_fetch_add_explicit(&g_alloc_trap_hits, 1u, memory_order_relaxed);
	}
	return __real_malloc(size);
}

void *__wrap_calloc(size_t nmemb, size_t size) {
	if (atomic_load_explicit(&g_alloc_trap_active, memory_order_relaxed) != 0u) {
		atomic_fetch_add_explicit(&g_alloc_trap_hits, 1u, memory_order_relaxed);
	}
	return __real_calloc(nmemb, size);
}

void *__wrap_realloc(void *ptr, size_t size) {
	if (atomic_load_explicit(&g_alloc_trap_active, memory_order_relaxed) != 0u) {
		atomic_fetch_add_explicit(&g_alloc_trap_hits, 1u, memory_order_relaxed);
	}
	return __real_realloc(ptr, size);
}

void __wrap_free(void *ptr) {
	if (atomic_load_explicit(&g_alloc_trap_active, memory_order_relaxed) != 0u && ptr != NULL) {
		atomic_fetch_add_explicit(&g_alloc_trap_hits, 1u, memory_order_relaxed);
	}
	__real_free(ptr);
}

static void alloc_trap_begin(void) {
	atomic_store_explicit(&g_alloc_trap_hits, 0u, memory_order_relaxed);
	atomic_store_explicit(&g_alloc_trap_active, 1u, memory_order_seq_cst);
}

static uint64_t alloc_trap_end(void) {
	atomic_store_explicit(&g_alloc_trap_active, 0u, memory_order_seq_cst);
	return atomic_load_explicit(&g_alloc_trap_hits, memory_order_relaxed);
}
#else
static void alloc_trap_begin(void) {}
static uint64_t alloc_trap_end(void) { return 0u; }
#endif

static int g_tests_passed = 0;

static struct garnet_audio_display_desc make_desc(uint64_t reg_id, const char *name,
                                                  bool supports_vol, bool supports_mute,
                                                  uint32_t vcp_max, uint32_t vcp_cur) {
	struct garnet_audio_display_desc d;
	memset(&d, 0, sizeof(d));
	d.registry_id = reg_id;
	d.display_id = (uint32_t)(reg_id & 0xFFFFFFFFu);
	d.hda_endpoint_id = 1u;
	d.transport = GARNET_AUDIO_TRANSPORT_DISPLAYPORT;
	if (name != NULL) {
		snprintf(d.name, sizeof(d.name), "%s", name);
	}
	d.supports_speaker_volume = supports_vol;
	d.supports_mute_vcp = supports_mute;
	d.vcp_min = 0u;
	d.vcp_max = vcp_max;
	d.vcp_current = vcp_cur;
	d.initial_muted = false;
	d.sample_rate_mask = GARNET_AUDIO_RATE_44100 | GARNET_AUDIO_RATE_48000 | GARNET_AUDIO_RATE_96000;
	d.nominal_sample_rate = 48000u;
	d.max_channels = 2u;
	return d;
}

static void test_scalar_db_vcp_roundtrip(void) {
	const uint32_t max_profiles[] = { 100u, 63u, 255u };
	for (size_t p = 0u; p < sizeof(max_profiles) / sizeof(max_profiles[0]); ++p) {
		const uint32_t vmax = max_profiles[p];
		for (uint32_t v = 0u; v <= vmax; ++v) {
			const float s = garnet_audio_vcp_to_scalar(v, 0u, vmax);
			assert(s >= 0.0f && s <= 1.0f);
			const float db =
			    garnet_audio_scalar_to_db(s, GARNET_AUDIO_DEFAULT_MIN_DB, GARNET_AUDIO_DEFAULT_MAX_DB);
			assert(db >= GARNET_AUDIO_DEFAULT_MIN_DB - 1e-4f &&
			       db <= GARNET_AUDIO_DEFAULT_MAX_DB + 1e-4f);
			const float s2 =
			    garnet_audio_db_to_scalar(db, GARNET_AUDIO_DEFAULT_MIN_DB, GARNET_AUDIO_DEFAULT_MAX_DB);
			assert(fabsf(s - s2) < 1e-5f);
			const uint32_t v2 = garnet_audio_scalar_to_vcp(s2, 0u, vmax);
			assert(v2 == v);
		}
	}

	/* Non-zero VCP minimum offset round-trip. */
	for (uint32_t v = 10u; v <= 110u; ++v) {
		const float s = garnet_audio_vcp_to_scalar(v, 10u, 110u);
		const uint32_t v2 = garnet_audio_scalar_to_vcp(s, 10u, 110u);
		assert(v2 == v);
	}

	/* Boundary clamping and NaN/Inf sanitization. */
	assert(garnet_audio_scalar_to_db(-1.5f, -60.0f, 0.0f) == -60.0f);
	assert(garnet_audio_scalar_to_db(2.5f, -60.0f, 0.0f) == 0.0f);
	assert(garnet_audio_scalar_to_db(NAN, -60.0f, 0.0f) == -60.0f);
	assert(garnet_audio_db_to_scalar(-120.0f, -60.0f, 0.0f) == 0.0f);
	assert(garnet_audio_db_to_scalar(12.0f, -60.0f, 0.0f) == 1.0f);
	assert(garnet_audio_db_to_scalar(NAN, -60.0f, 0.0f) == 0.0f);
	assert(garnet_audio_scalar_to_vcp(NAN, 0u, 100u) == 0u);
	assert(garnet_audio_scalar_to_vcp(-INFINITY, 0u, 100u) == 0u);
	assert(garnet_audio_scalar_to_vcp(INFINITY, 0u, 100u) == 100u);
	assert(garnet_audio_scalar_to_vcp(0.5f, 100u, 100u) == 100u);
	assert(garnet_audio_vcp_to_scalar(50u, 100u, 100u) == 0.0f);

	g_tests_passed++;
}

static void test_vcp_8d_mute_and_volume_up_unmute(void) {
	struct garnet_audio_core core;
	garnet_audio_core_init(&core, NULL);

	struct garnet_audio_display_desc desc = make_desc(0x1001u, "Display DP-1", true, true, 100u, 50u);
	struct garnet_audio_reconcile_result r = garnet_audio_reconcile_displays(&core, &desc, 1u);
	assert(r.topology_changed && r.active_count == 1u);

	/* Mute via VCP 0x8D: only mute VCP should be written, not 0x62. */
	bool vol_changed = false;
	assert(garnet_audio_set_mute(&core, 0u, true, 100u, &vol_changed));
	assert(!vol_changed);

	struct garnet_audio_hw_cmd cmd;
	assert(!garnet_audio_poll_flush(&core, 0u, 110u, &cmd));
	assert(garnet_audio_poll_flush(&core, 0u, 116u, &cmd));
	assert(cmd.write_mute);
	assert(cmd.mute_vcp_value == GARNET_AUDIO_VCP_MUTE_ON);
	assert(!cmd.write_volume);
	assert(!cmd.used_volume_mute_fallback);
	garnet_audio_complete_flush(&core, 0u, 120u, true);

	/* Volume Down while muted updates logical target without sending 0x62 while muted. */
	bool mute_changed = false;
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.40f, 130u, &mute_changed));
	assert(!mute_changed);
	assert(core.devices[0].muted);
	assert(core.devices[0].target_vcp == 40u);
	assert(core.devices[0].restore_vcp == 40u);
	assert(!garnet_audio_poll_flush(&core, 0u, 250u, &cmd));

	/* Volume Up while muted unmutes cleanly and emits both unmute (0x8D=2) and volume (0x62=46). */
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.46f, 260u, &mute_changed));
	assert(mute_changed);
	assert(!core.devices[0].muted);
	assert(garnet_audio_poll_flush(&core, 0u, 276u, &cmd));
	assert(cmd.write_mute);
	assert(cmd.mute_vcp_value == GARNET_AUDIO_VCP_MUTE_OFF);
	assert(cmd.write_volume);
	assert(cmd.volume_vcp_value == 46u);
	garnet_audio_complete_flush(&core, 0u, 280u, true);

	g_tests_passed++;
}

static void test_vcp_62_zero_mute_fallback(void) {
	struct garnet_audio_core core;
	garnet_audio_core_init(&core, NULL);

	struct garnet_audio_display_desc desc =
	    make_desc(0x2002u, "Display HDMI-1", true, false, 63u, 32u);
	desc.transport = GARNET_AUDIO_TRANSPORT_HDMI;
	struct garnet_audio_reconcile_result r = garnet_audio_reconcile_displays(&core, &desc, 1u);
	assert(r.topology_changed && r.active_count == 1u);

	/* Mute falls back to VCP 0x62 = 0 while preserving logical volume and restore target. */
	bool vol_changed = false;
	assert(garnet_audio_set_mute(&core, 0u, true, 1000u, &vol_changed));
	assert(!vol_changed);
	assert(core.devices[0].target_vcp == 32u);
	assert(core.devices[0].restore_vcp == 32u);

	struct garnet_audio_hw_cmd cmd;
	assert(garnet_audio_poll_flush(&core, 0u, 1016u, &cmd));
	assert(!cmd.write_mute);
	assert(cmd.write_volume);
	assert(cmd.volume_vcp_value == 0u);
	assert(cmd.used_volume_mute_fallback);
	garnet_audio_complete_flush(&core, 0u, 1020u, true);

	/* Unmute restores VCP 0x62 = 32 without ever emitting VCP 0x8D. */
	assert(garnet_audio_set_mute(&core, 0u, false, 1050u, &vol_changed));
	assert(!vol_changed);
	assert(!garnet_audio_poll_flush(&core, 0u, 1069u, &cmd));
	assert(garnet_audio_poll_flush(&core, 0u, 1070u, &cmd));
	assert(!cmd.write_mute);
	assert(cmd.write_volume);
	assert(cmd.volume_vcp_value == 32u);
	assert(!cmd.used_volume_mute_fallback);
	garnet_audio_complete_flush(&core, 0u, 1075u, true);

	/* Mute again, then Volume Up via dB setter unmutes cleanly in fallback mode. */
	assert(garnet_audio_set_mute(&core, 0u, true, 1130u, &vol_changed));
	assert(garnet_audio_poll_flush(&core, 0u, 1146u, &cmd));
	assert(cmd.volume_vcp_value == 0u);
	garnet_audio_complete_flush(&core, 0u, 1150u, true);

	bool mute_changed = false;
	assert(garnet_audio_set_volume_db(&core, 0u, -12.0f, 1210u, &mute_changed));
	assert(mute_changed);
	assert(!core.devices[0].muted);
	assert(garnet_audio_poll_flush(&core, 0u, 1226u, &cmd));
	assert(!cmd.write_mute);
	assert(cmd.write_volume);
	assert(cmd.volume_vcp_value == garnet_audio_scalar_to_vcp(0.8f, 0u, 63u));
	garnet_audio_complete_flush(&core, 0u, 1230u, true);

	g_tests_passed++;
}

static void test_drag_to_zero_preserves_restore_target(void) {
	for (int mode = 0; mode < 2; ++mode) {
		const bool has_8d = (mode == 0);
		struct garnet_audio_core core;
		garnet_audio_core_init(&core, NULL);

		struct garnet_audio_display_desc desc =
		    make_desc(0x3000u + (uint64_t)mode, "Display ZeroEdge", true, has_8d, 100u, 65u);
		garnet_audio_reconcile_displays(&core, &desc, 1u);

		/* Dragging slider to 0.0 writes VCP 0 cleanly without losing restore_vcp (65). */
		bool mute_changed = false;
		assert(garnet_audio_set_volume_scalar(&core, 0u, 0.0f, 100u, &mute_changed));
		assert(!mute_changed);
		assert(core.devices[0].target_vcp == 0u);
		assert(core.devices[0].restore_vcp == 65u);

		struct garnet_audio_hw_cmd cmd;
		assert(garnet_audio_poll_flush(&core, 0u, 116u, &cmd));
		assert(cmd.write_volume && cmd.volume_vcp_value == 0u);
		garnet_audio_complete_flush(&core, 0u, 120u, true);

		/* Calling set_mute(false) while already unmuted must NOT jump back to 65. */
		bool vol_changed = false;
		assert(garnet_audio_set_mute(&core, 0u, false, 180u, &vol_changed));
		assert(!vol_changed);
		assert(core.devices[0].target_vcp == 0u);
		assert(core.devices[0].restore_vcp == 65u);

		/* Explicit mute then unmute from 0.0 restores saved target 65. */
		assert(garnet_audio_set_mute(&core, 0u, true, 200u, &vol_changed));
		assert(core.devices[0].restore_vcp == 65u);
		if (garnet_audio_poll_flush(&core, 0u, 220u, &cmd)) {
			garnet_audio_complete_flush(&core, 0u, 225u, true);
		}

		assert(garnet_audio_set_mute(&core, 0u, false, 300u, &vol_changed));
		assert(vol_changed);
		assert(core.devices[0].target_vcp == 65u);
		assert(fabsf(core.devices[0].volume_scalar - 0.65f) < 1e-5f);
		assert(garnet_audio_poll_flush(&core, 0u, 320u, &cmd));
		assert(cmd.write_volume && cmd.volume_vcp_value == 65u);
		if (has_8d) {
			assert(cmd.write_mute && cmd.mute_vcp_value == GARNET_AUDIO_VCP_MUTE_OFF);
		} else {
			assert(!cmd.write_mute);
		}
		garnet_audio_complete_flush(&core, 0u, 325u, true);
	}

	g_tests_passed++;
}

static void test_rapid_coalescing_and_settle_pacing(void) {
	struct garnet_audio_core core;
	garnet_audio_core_init(&core, NULL);

	struct garnet_audio_display_desc desc = make_desc(0x4004u, "Display Fast", true, true, 100u, 20u);
	garnet_audio_reconcile_displays(&core, &desc, 1u);

	/* Idle state must report no pending timer wakeups (0 Hz idle). */
	bool has_pending = true;
	assert(garnet_audio_next_due_ms(&core, 100u, &has_pending) == 0u);
	assert(!has_pending);

	/* 50 rapid slider ticks within 15 ms collapse into a single write of the latest value (70). */
	for (uint32_t i = 1u; i <= 50u; ++i) {
		const float s = (float)(20u + i) / 100.0f;
		assert(garnet_audio_set_volume_scalar(&core, 0u, s, 100u + ((i - 1u) % 15u), NULL));
	}
	assert(core.devices[0].coalesced_events == 49u);

	const uint64_t next_due = garnet_audio_next_due_ms(&core, 110u, &has_pending);
	assert(has_pending && next_due == 116u);

	struct garnet_audio_hw_cmd cmd;
	assert(!garnet_audio_poll_flush(&core, 0u, 115u, &cmd));
	assert(garnet_audio_poll_flush(&core, 0u, 116u, &cmd));
	assert(cmd.write_volume && cmd.volume_vcp_value == 70u);
	assert(core.devices[0].hw_writes_dispatched == 1u);

	/* Rapid changes while first write is in flight coalesce into one follow-up after settle delay. */
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.75f, 120u, NULL));
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.80f, 125u, NULL));
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.88f, 130u, NULL));
	assert(!garnet_audio_poll_flush(&core, 0u, 135u, &cmd));

	garnet_audio_complete_flush(&core, 0u, 140u, true);
	assert(core.devices[0].dirty);
	assert(!garnet_audio_poll_flush(&core, 0u, 189u, &cmd));
	assert(garnet_audio_poll_flush(&core, 0u, 190u, &cmd));
	assert(cmd.write_volume && cmd.volume_vcp_value == 88u);
	garnet_audio_complete_flush(&core, 0u, 195u, true);

	/* Round-trip back to committed value before flush fires skips redundant I2C write. */
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.50f, 300u, NULL));
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.88f, 305u, NULL));
	assert(!core.devices[0].dirty);
	assert(!garnet_audio_poll_flush(&core, 0u, 400u, &cmd));
	assert(core.devices[0].hw_writes_dispatched == 2u);

	g_tests_passed++;
}

static void test_nak_circuit_breaker_and_recovery(void) {
	struct garnet_audio_core core;
	garnet_audio_core_init(&core, NULL);

	struct garnet_audio_display_desc desc = make_desc(0x5005u, "Display Flaky", true, true, 100u, 30u);
	garnet_audio_reconcile_displays(&core, &desc, 1u);

	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.60f, 100u, NULL));
	struct garnet_audio_hw_cmd cmd;

	/* Failure 1 & 2 retry after min_interval_ms (50 ms). */
	assert(garnet_audio_poll_flush(&core, 0u, 116u, &cmd));
	garnet_audio_complete_flush(&core, 0u, 120u, false);
	assert(core.devices[0].consecutive_failures == 1u);
	assert(core.devices[0].backoff_until_ms == 0u);

	assert(garnet_audio_poll_flush(&core, 0u, 170u, &cmd));
	garnet_audio_complete_flush(&core, 0u, 175u, false);
	assert(core.devices[0].consecutive_failures == 2u);
	assert(core.devices[0].backoff_until_ms == 0u);

	/* Failure 3 trips NAK circuit breaker for 5000 ms. */
	assert(garnet_audio_poll_flush(&core, 0u, 225u, &cmd));
	garnet_audio_complete_flush(&core, 0u, 230u, false);
	assert(core.devices[0].consecutive_failures == 3u);
	assert(core.devices[0].backoff_until_ms == 5230u);
	assert(!garnet_audio_poll_flush(&core, 0u, 5229u, &cmd));

	/* After backoff expires, a successful write resets breaker cleanly. */
	assert(garnet_audio_poll_flush(&core, 0u, 5230u, &cmd));
	garnet_audio_complete_flush(&core, 0u, 5235u, true);
	assert(core.devices[0].consecutive_failures == 0u);
	assert(core.devices[0].backoff_until_ms == 0u);
	assert(!core.devices[0].dirty);

	g_tests_passed++;
}

static void test_hpd_fail_closed_and_opt_out_policy(void) {
	/* Boot-arg and env opt-out token parsers. */
	assert(garnet_audio_parse_boot_args_disabled("debug=0x100 garnet-ddc=0 keepsyms=1"));
	assert(garnet_audio_parse_boot_args_disabled("garnet-i2c=0"));
	assert(!garnet_audio_parse_boot_args_disabled("garnet-ddc=0 garnet-ddc=1"));
	assert(garnet_audio_parse_boot_args_disabled("garnet-ddc=1 garnet-ddc=0"));
	assert(!garnet_audio_parse_boot_args_disabled("garnet-ddc=1 garnet-ddc=01 xgarnet-ddc=0"));
	assert(!garnet_audio_parse_boot_args_disabled(NULL));

	assert(garnet_audio_parse_env_opt_out("0"));
	assert(garnet_audio_parse_env_opt_out("FALSE"));
	assert(garnet_audio_parse_env_opt_out("off"));
	assert(garnet_audio_parse_env_opt_out("No"));
	assert(!garnet_audio_parse_env_opt_out("1"));
	assert(!garnet_audio_parse_env_opt_out("true"));
	assert(!garnet_audio_parse_env_opt_out(NULL));

	struct garnet_audio_core core;
	garnet_audio_core_init(&core, NULL);

	struct garnet_audio_display_desc snap[4];
	snap[0] = make_desc(0xA001u, "External DP Monitor", true, true, 100u, 50u);
	snap[1] = make_desc(0xA002u, "Non-DDC TV", false, false, 100u, 50u);
	snap[2] = make_desc(0xA003u, "Invalid VCP Range", true, false, 0u, 0u);
	snap[3] = make_desc(0xA004u, "External HDMI Monitor", true, false, 255u, 128u);
	snap[3].transport = GARNET_AUDIO_TRANSPORT_HDMI;

	struct garnet_audio_reconcile_result r = garnet_audio_reconcile_displays(&core, snap, 4u);
	assert(r.topology_changed);
	assert(r.active_count == 2u);

	uint32_t ids[GARNET_AUDIO_MAX_DISPLAYS];
	assert(garnet_audio_active_device_ids(&core, ids, GARNET_AUDIO_MAX_DISPLAYS) == 2u);

	/* Verify deterministic AudioObjectID decode round-trip for every child object. */
	uint32_t slot = 99u;
	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	assert(garnet_audio_decode_object_id(core.devices[0].device_object_id, &slot, &kind));
	assert(slot == 0u && kind == GARNET_AUDIO_OBJ_DEVICE);
	assert(garnet_audio_decode_object_id(core.devices[0].stream_object_id, &slot, &kind));
	assert(slot == 0u && kind == GARNET_AUDIO_OBJ_STREAM);
	assert(garnet_audio_decode_object_id(core.devices[0].volume_object_id, &slot, &kind));
	assert(slot == 0u && kind == GARNET_AUDIO_OBJ_VOLUME);
	assert(garnet_audio_decode_object_id(core.devices[0].mute_object_id, &slot, &kind));
	assert(slot == 0u && kind == GARNET_AUDIO_OBJ_MUTE);
	assert(!garnet_audio_decode_object_id(1u, &slot, &kind));
	assert(!garnet_audio_decode_object_id(0x105u, &slot, &kind));

	/* UID lookup & sample-rate validation. */
	const struct garnet_audio_device_state *found =
	    garnet_audio_find_device_by_uid(&core, core.devices[1].uid);
	assert(found != NULL && found->registry_id == 0xA004u);
	assert(garnet_audio_set_nominal_sample_rate(&core, 1u, 96000u));
	assert(!garnet_audio_set_nominal_sample_rate(&core, 1u, 192000u));

	/* External VCP sync updates cached state without marking dirty. */
	snap[3].vcp_current = 200u;
	r = garnet_audio_reconcile_displays(&core, snap, 4u);
	assert(!r.topology_changed);
	assert((r.controls_changed_mask & (1u << 1)) != 0u);
	assert(core.devices[1].target_vcp == 200u);
	assert(!core.devices[1].dirty);

	/* HPD unplug first display while second stays active and untouched. */
	r = garnet_audio_reconcile_displays(&core, &snap[3], 1u);
	assert(r.topology_changed);
	assert(r.active_count == 1u);
	assert((r.removed_mask & (1u << 0)) != 0u);
	assert(!core.devices[0].active);
	assert(core.devices[1].active && core.devices[1].target_vcp == 200u);

	/* garnet-ddc=0 / garnet-i2c=0 disables DDC I/O without hiding CoreAudio PCM devices. */
	struct garnet_audio_policy ddc_off;
	garnet_audio_policy_default(&ddc_off);
	ddc_off.ddc_disabled = true;
	assert(!garnet_audio_core_set_policy(&core, &ddc_off));
	assert(core.active_count == 1u);
	assert(garnet_audio_set_volume_scalar(&core, 1u, 0.25f, 1000u, NULL));
	struct garnet_audio_hw_cmd suppressed_cmd;
	assert(!garnet_audio_poll_flush(&core, 1u, 5000u, &suppressed_cmd));
	assert(!core.devices[1].dirty);

	/* Explicit plugin opt-out (GARNET_DISPLAY_AUDIO=0 / pref Disabled) still hides devices fail-closed. */
	struct garnet_audio_policy opt_out;
	garnet_audio_policy_default(&opt_out);
	opt_out.opt_out = true;
	assert(garnet_audio_core_set_policy(&core, &opt_out));
	assert(core.active_count == 0u);
	r = garnet_audio_reconcile_displays(&core, snap, 4u);
	assert(!r.topology_changed && r.active_count == 0u);

	g_tests_passed++;
}

static void test_zero_alloc_invariants(void) {
	struct garnet_audio_core core;
	garnet_audio_core_init(&core, NULL);
	struct garnet_audio_display_desc desc = make_desc(0x7007u, "RT Monitor", true, true, 100u, 45u);
	garnet_audio_reconcile_displays(&core, &desc, 1u);

	/* Enforce zero heap allocations across HAL control callbacks. */
	alloc_trap_begin();

	struct garnet_audio_hw_cmd cmd;
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.72f, 500u, NULL));
	assert(garnet_audio_set_mute(&core, 0u, true, 505u, NULL));
	assert(garnet_audio_set_mute(&core, 0u, false, 510u, NULL));
	assert(garnet_audio_poll_flush(&core, 0u, 520u, &cmd));
	garnet_audio_complete_flush(&core, 0u, 525u, true);

	const uint64_t alloc_hits = alloc_trap_end();
	assert(alloc_hits == 0u);

	g_tests_passed++;
}

static void test_format_change_utf8_truncation_and_gpu_filter(void) {
	struct garnet_audio_core core;
	garnet_audio_core_init(&core, NULL);

	/* 1. Channel-count change on existing display must flag format_changed_mask. */
	struct garnet_audio_display_desc desc = make_desc(0x8008u, "DP 8ch Display", true, true, 100u, 50u);
	desc.max_channels = 8u;
	struct garnet_audio_reconcile_result res = garnet_audio_reconcile_displays(&core, &desc, 1u);
	assert(res.added_mask == 1u);
	assert(res.format_changed_mask == 0u);
	assert(core.devices[0].max_channels == 8u);

	/* Re-reconcile with same channels: no format change. */
	res = garnet_audio_reconcile_displays(&core, &desc, 1u);
	assert(res.added_mask == 0u);
	assert(res.format_changed_mask == 0u);

	/* Shrink 8ch -> 2ch in-place: must set format_changed_mask for slot 0. */
	desc.max_channels = 2u;
	res = garnet_audio_reconcile_displays(&core, &desc, 1u);
	assert(res.added_mask == 0u);
	assert(res.removed_mask == 0u);
	assert(res.format_changed_mask == 1u);
	assert(core.devices[0].max_channels == 2u);

	/* 2. Multi-byte UTF-8 name truncation must never split a codepoint. */
	/* 1 ASCII byte + 21 x 3-byte CJK chars = 64 bytes; buffer is 64 bytes (63 usable).
	 * Must truncate cleanly to 1 + 20*3 = 61 bytes, ending on a complete 3-byte char. */
	char cjk_name[64];
	cjk_name[0] = 'A';
	for (size_t i = 0u; i < 20u; ++i) {
		cjk_name[1u + i * 3u + 0u] = (char)0xE4;
		cjk_name[1u + i * 3u + 1u] = (char)0xB8;
		cjk_name[1u + i * 3u + 2u] = (char)0xAD;
	}
	/* Append truncated partial 3-byte lead + continuation (2 bytes) before NUL. */
	cjk_name[61] = (char)0xE4;
	cjk_name[62] = (char)0xB8;
	cjk_name[63] = '\0';

	struct garnet_audio_display_desc utf8_desc = make_desc(0x8009u, "", true, true, 100u, 50u);
	memcpy(utf8_desc.name, cjk_name, sizeof(utf8_desc.name));
	struct garnet_audio_display_desc both[2] = { desc, utf8_desc };
	res = garnet_audio_reconcile_displays(&core, both, 2u);
	assert(res.active_count == 2u);
	assert(strlen(core.devices[1].name) == 61u);
	assert((unsigned char)core.devices[1].name[60] == 0xADu);

	/* Leading invalid UTF-8 byte falls back to ASCII fallback name. */
	struct garnet_audio_display_desc bad_utf8 = make_desc(0x800Au, "", true, true, 100u, 50u);
	bad_utf8.name[0] = (char)0xFF;
	bad_utf8.name[1] = 'X';
	bad_utf8.name[2] = '\0';
	struct garnet_audio_display_desc three[3] = { desc, utf8_desc, bad_utf8 };
	res = garnet_audio_reconcile_displays(&core, three, 3u);
	assert(res.active_count == 3u);
	assert(strcmp(core.devices[2].name, "External Display Audio") == 0);

	/* 3. Garnet framebuffer / RDNA4 PCI filter rejects iGPU and older GPUs. */
	assert(garnet_audio_is_garnet_framebuffer_class("AMDGarnetPrimaryFramebuffer"));
	assert(garnet_audio_is_garnet_framebuffer_class("GarnetFramebuffer"));
	assert(!garnet_audio_is_garnet_framebuffer_class("AppleIntelFramebuffer"));
	assert(!garnet_audio_is_garnet_framebuffer_class("AMDRadeonX6000_AMDRadeonX6000Framebuffer"));
	assert(!garnet_audio_is_garnet_framebuffer_class(NULL));

	assert(garnet_audio_is_rdna4_pci_ids(0x1002u, 0x7590u)); /* Navi 44 */
	assert(garnet_audio_is_rdna4_pci_ids(0x1002u, 0x7550u)); /* Navi 48 */
	assert(garnet_audio_is_rdna4_pci_ids(0x1002u, 0x7551u)); /* Navi 48 PRO */
	assert(!garnet_audio_is_rdna4_pci_ids(0x8086u, 0x3E98u)); /* Intel iGPU */
	assert(!garnet_audio_is_rdna4_pci_ids(0x1002u, 0x73BFu)); /* RDNA2 RX 6800 */

	g_tests_passed++;
}

static size_t build_test_eld_v2(uint8_t *buf, size_t buf_size, const char *monitor_name,
                                size_t raw_mnl, uint8_t sad_count) {
	const size_t raw_len = 20u + raw_mnl + (size_t)sad_count * 3u;
	const size_t aligned_len = (raw_len + 3u) & ~(size_t)3u;
	assert(aligned_len <= buf_size);
	memset(buf, 0, aligned_len);
	buf[0] = (uint8_t)(2u << 3); /* ELD v2 */
	buf[2] = (uint8_t)((aligned_len - 4u) / 4u);
	buf[4] = (uint8_t)((3u << 5) | (raw_mnl & 0x1Fu));
	buf[5] = (uint8_t)(((sad_count & 0x0Fu) << 4) | (1u << 2));
	buf[7] = 0x01u;
	if (monitor_name != NULL && raw_mnl > 0u) {
		memcpy(buf + 20u, monitor_name, raw_mnl);
	}
	return aligned_len;
}

static void test_eld_monitor_name_fallback(void) {
	uint8_t eld[64];
	char parsed[GARNET_AUDIO_NAME_MAX];

	/* 1. Valid HDA ELD v2 packet with monitor name + SADs. */
	const size_t len1 = build_test_eld_v2(eld, sizeof(eld), "LG ULTRAGEAR", 12u, 2u);
	alloc_trap_begin();
	assert(garnet_audio_parse_eld_monitor_name(eld, len1, parsed, sizeof(parsed)));
	assert(strcmp(parsed, "LG ULTRAGEAR") == 0);

	/* 2. Trailing spaces and EDID LF terminator are trimmed cleanly. */
	const size_t len2 = build_test_eld_v2(eld, sizeof(eld), "  DELL U2723QE\n ", 16u, 1u);
	assert(garnet_audio_parse_eld_monitor_name(eld, len2, parsed, sizeof(parsed)));
	assert(strcmp(parsed, "DELL U2723QE") == 0);

	/* 3. Fallback triggers for empty, whitespace, and "Unknown Display", not real names. */
	assert(garnet_audio_name_needs_eld_fallback(NULL));
	assert(garnet_audio_name_needs_eld_fallback(""));
	assert(garnet_audio_name_needs_eld_fallback("   \t\n"));
	assert(garnet_audio_name_needs_eld_fallback("Unknown Display"));
	assert(garnet_audio_name_needs_eld_fallback(" Unknown Display "));
	assert(!garnet_audio_name_needs_eld_fallback("LG ULTRAGEAR"));
	assert(!garnet_audio_name_needs_eld_fallback("Unknown Display Pro"));

	char desc_name[GARNET_AUDIO_NAME_MAX];
	snprintf(desc_name, sizeof(desc_name), "%s", "Unknown Display");
	assert(garnet_audio_apply_eld_name_fallback(desc_name, sizeof(desc_name), eld, len2));
	assert(strcmp(desc_name, "DELL U2723QE") == 0);

	/* Existing non-fallback display name is preserved untouched. */
	snprintf(desc_name, sizeof(desc_name), "%s", "Studio Display");
	assert(!garnet_audio_apply_eld_name_fallback(desc_name, sizeof(desc_name), eld, len2));
	assert(strcmp(desc_name, "Studio Display") == 0);

	/* Empty display name adopts ELD fallback. */
	desc_name[0] = '\0';
	assert(garnet_audio_apply_eld_name_fallback(desc_name, sizeof(desc_name), eld, len2));
	assert(strcmp(desc_name, "DELL U2723QE") == 0);

	/* 4. Reject malformed/invalid ELD packets cleanly (fail closed). */
	uint8_t bad[64];
	const size_t bad_len = build_test_eld_v2(bad, sizeof(bad), "BENQ EX2710", 11u, 1u);

	/* Wrong ELD version (v1 instead of v2). */
	bad[0] = (uint8_t)(1u << 3);
	assert(!garnet_audio_parse_eld_monitor_name(bad, bad_len, parsed, sizeof(parsed)));
	bad[0] = (uint8_t)(2u << 3);

	/* Truncated packet shorter than 20 + MNL. */
	assert(!garnet_audio_parse_eld_monitor_name(bad, 19u, parsed, sizeof(parsed)));
	assert(!garnet_audio_parse_eld_monitor_name(bad, 20u + 10u, parsed, sizeof(parsed)));

	/* Baseline_ELD_Len smaller than 20 + MNL. */
	bad[2] = 5u; /* 4 + 20 = 24 < 31 */
	assert(!garnet_audio_parse_eld_monitor_name(bad, bad_len, parsed, sizeof(parsed)));
	bad[2] = (uint8_t)((bad_len - 4u) / 4u);

	/* MNL == 0 or MNL > 16. */
	bad[4] = (uint8_t)(3u << 5);
	assert(!garnet_audio_parse_eld_monitor_name(bad, bad_len, parsed, sizeof(parsed)));
	bad[4] = (uint8_t)((3u << 5) | 17u);
	assert(!garnet_audio_parse_eld_monitor_name(bad, sizeof(bad), parsed, sizeof(parsed)));
	bad[4] = (uint8_t)((3u << 5) | 11u);

	/* Non-printable byte in monitor name. */
	bad[23] = 0x7Fu;
	assert(!garnet_audio_parse_eld_monitor_name(bad, bad_len, parsed, sizeof(parsed)));
	bad[23] = (uint8_t)'Q';

	/* Whitespace-only monitor name. */
	const size_t space_len = build_test_eld_v2(bad, sizeof(bad), "      ", 6u, 0u);
	assert(!garnet_audio_parse_eld_monitor_name(bad, space_len, parsed, sizeof(parsed)));

	/* Small output buffer truncates cleanly with NUL terminator. */
	char tiny[5];
	assert(garnet_audio_parse_eld_monitor_name(eld, len2, tiny, sizeof(tiny)));
	assert(strcmp(tiny, "DELL") == 0);
	assert(!garnet_audio_parse_eld_monitor_name(eld, len2, tiny, 1u));
	assert(!garnet_audio_parse_eld_monitor_name(NULL, len2, parsed, sizeof(parsed)));

	assert(alloc_trap_end() == 0u);

	g_tests_passed++;
}

static void test_ddcci_vcp_framing_and_reply_decode(void) {
	alloc_trap_begin();

	uint8_t get62[5];
	garnet_audio_ddcci_encode_get_vcp(GARNET_AUDIO_VCP_SPEAKER_VOLUME, get62);
	assert(get62[0] == 0x51u && get62[1] == 0x82u && get62[2] == 0x01u && get62[3] == 0x62u);
	assert(get62[4] == (uint8_t)(0x6Eu ^ 0x51u ^ 0x82u ^ 0x01u ^ 0x62u));

	uint8_t set62[7];
	garnet_audio_ddcci_encode_set_vcp(GARNET_AUDIO_VCP_SPEAKER_VOLUME, 75u, set62);
	assert(set62[0] == 0x51u && set62[1] == 0x84u && set62[2] == 0x03u && set62[3] == 0x62u);
	assert(set62[4] == 0x00u && set62[5] == 75u);
	assert(set62[6] == (uint8_t)(0x6Eu ^ 0x51u ^ 0x84u ^ 0x03u ^ 0x62u ^ 0x00u ^ 75u));

	/* Valid VCP 0x62 reply: max=100, cur=75. */
	uint8_t rep[11] = { 0x6Eu, 0x88u, 0x02u, 0x00u, 0x62u, 0x00u, 0x00u, 0x64u, 0x00u, 0x4Bu, 0x00u };
	uint8_t chk = 0x50u;
	for (size_t i = 0u; i < 10u; ++i) {
		chk ^= rep[i];
	}
	rep[10] = chk;
	uint16_t cur = 0u, maxv = 0u;
	assert(garnet_audio_ddcci_decode_vcp_reply(rep, sizeof(rep), 0x62u, &cur, &maxv));
	assert(cur == 75u && maxv == 100u);

	/* Valid VCP 0x8D unmuted reply: max=2, cur=2. */
	uint8_t rep8d[11] = { 0x6Eu, 0x88u, 0x02u, 0x00u, 0x8Du, 0x01u, 0x00u, 0x02u, 0x00u, 0x02u, 0x00u };
	chk = 0x50u;
	for (size_t i = 0u; i < 10u; ++i) {
		chk ^= rep8d[i];
	}
	rep8d[10] = chk;
	assert(garnet_audio_ddcci_decode_vcp_reply(rep8d, sizeof(rep8d), 0x8Du, &cur, NULL));
	assert(cur == GARNET_AUDIO_VCP_MUTE_OFF);

	/* Unsupported VCP reply (resultCode=1) must fail closed so mute falls back to 0x62=0. */
	rep8d[3] = 0x01u;
	chk = 0x50u;
	for (size_t i = 0u; i < 10u; ++i) {
		chk ^= rep8d[i];
	}
	rep8d[10] = chk;
	assert(!garnet_audio_ddcci_decode_vcp_reply(rep8d, sizeof(rep8d), 0x8Du, &cur, NULL));

	/* Bad checksum, mismatched VCP, truncated reply, zero max, and cur > max fail closed. */
	rep[10] ^= 0x01u;
	assert(!garnet_audio_ddcci_decode_vcp_reply(rep, sizeof(rep), 0x62u, &cur, &maxv));
	rep[10] ^= 0x01u;
	assert(!garnet_audio_ddcci_decode_vcp_reply(rep, sizeof(rep), 0x10u, &cur, &maxv));
	assert(!garnet_audio_ddcci_decode_vcp_reply(rep, 10u, 0x62u, &cur, &maxv));

	rep[7] = 0x00u; /* max=0 */
	chk = 0x50u;
	for (size_t i = 0u; i < 10u; ++i) {
		chk ^= rep[i];
	}
	rep[10] = chk;
	assert(!garnet_audio_ddcci_decode_vcp_reply(rep, sizeof(rep), 0x62u, &cur, &maxv));

	rep[7] = 0x32u; /* max=50 < cur=75 */
	chk = 0x50u;
	for (size_t i = 0u; i < 10u; ++i) {
		chk ^= rep[i];
	}
	rep[10] = chk;
	assert(!garnet_audio_ddcci_decode_vcp_reply(rep, sizeof(rep), 0x62u, &cur, &maxv));
	assert(!garnet_audio_ddcci_decode_vcp_reply(NULL, sizeof(rep), 0x62u, &cur, &maxv));

	assert(alloc_trap_end() == 0u);
	g_tests_passed++;
}

static void test_fb_audio_state_classification_and_modeset_recheck(void) {
	alloc_trap_begin();

	assert(garnet_audio_classify_fb_state("active (DP DIG1 EP0 48000Hz 2ch N=0x8000 eld=32B)") ==
	       GARNET_AUDIO_FB_STATE_READY);
	assert(garnet_audio_classify_fb_state("active (HDMI DIG2 EP1 48000Hz 8ch N=6144 CTS=148500 eld=48B)") ==
	       GARNET_AUDIO_FB_STATE_READY);
	assert(garnet_audio_classify_fb_state("ready (EP0 DIG1 sads=2 ch=2)") ==
	       GARNET_AUDIO_FB_STATE_READY);
	assert(garnet_audio_classify_fb_state("inactive (modeset)") ==
	       GARNET_AUDIO_FB_STATE_TRANSIENT_MODESET);

	assert(garnet_audio_classify_fb_state("inactive (hpd-unplug)") ==
	       GARNET_AUDIO_FB_STATE_INACTIVE);
	assert(garnet_audio_classify_fb_state("inactive (dpms-off)") ==
	       GARNET_AUDIO_FB_STATE_INACTIVE);
	assert(garnet_audio_classify_fb_state("inactive (s3-sleep)") ==
	       GARNET_AUDIO_FB_STATE_INACTIVE);
	assert(garnet_audio_classify_fb_state("inactive (stop)") ==
	       GARNET_AUDIO_FB_STATE_INACTIVE);
	assert(garnet_audio_classify_fb_state("off (garnet-audio=0)") ==
	       GARNET_AUDIO_FB_STATE_INACTIVE);
	assert(garnet_audio_classify_fb_state("unsupported (no EDID audio)") ==
	       GARNET_AUDIO_FB_STATE_INACTIVE);
	assert(garnet_audio_classify_fb_state(NULL) == GARNET_AUDIO_FB_STATE_INACTIVE);
	assert(garnet_audio_classify_fb_state("") == GARNET_AUDIO_FB_STATE_INACTIVE);

	/* Bounded modeset re-check retries recover when modeset finishes and cap cleanly if stuck. */
	struct garnet_audio_modeset_recheck recheck;
	memset(&recheck, 0, sizeof(recheck));
	uint32_t delay_ms = 0u;

	for (uint32_t i = 0u; i < (uint32_t)GARNET_AUDIO_MODESET_RETRY_MAX; ++i) {
		assert(garnet_audio_modeset_recheck_next(&recheck, true, &delay_ms));
		assert(delay_ms == (uint32_t)GARNET_AUDIO_MODESET_RETRY_MS);
		assert(recheck.pending && recheck.retries_used == i + 1u);
	}
	assert(!garnet_audio_modeset_recheck_next(&recheck, true, &delay_ms));
	assert(delay_ms == 0u && !recheck.pending);

	/* Property-change notification or transition to active resets the retry budget. */
	garnet_audio_modeset_recheck_reset(&recheck);
	assert(recheck.retries_used == 0u && !recheck.pending);
	assert(garnet_audio_modeset_recheck_next(&recheck, true, &delay_ms));
	assert(recheck.retries_used == 1u && delay_ms == (uint32_t)GARNET_AUDIO_MODESET_RETRY_MS);
	assert(!garnet_audio_modeset_recheck_next(&recheck, false, &delay_ms));
	assert(recheck.retries_used == 0u && !recheck.pending && delay_ms == 0u);

	assert(alloc_trap_end() == 0u);
	g_tests_passed++;
}

/* A monitor that does not answer VCP 0x62 gets its volume applied to the PCM stream. */
static void test_software_volume_without_vcp_62(void) {
	struct garnet_audio_core core;
	garnet_audio_core_init(&core, NULL);

	struct garnet_audio_display_desc desc = make_desc(0x51u, "Mute Only", true, false, 100u, 50u);
	desc.software_volume = true;
	(void)garnet_audio_reconcile_displays(&core, &desc, 1u);
	/* The placeholder reading must not attenuate the first playback. */
	assert(core.devices[0].volume_scalar == 1.0f);
	assert(garnet_audio_software_gain(&core, 0u) == 1.0f);

	bool changed = false;
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.5f, 1000u, &changed));
	const float half = garnet_audio_software_gain(&core, 0u);
	const float half_db = garnet_audio_scalar_to_db(0.5f, core.policy.min_db, core.policy.max_db);
	assert(fabsf(half - powf(10.0f, half_db / 20.0f)) < 1e-6f);
	assert(garnet_audio_set_mute(&core, 0u, true, 1001u, &changed));
	assert(garnet_audio_software_gain(&core, 0u) == 0.0f);
	assert(garnet_audio_set_mute(&core, 0u, false, 1002u, &changed));
	assert(garnet_audio_software_gain(&core, 0u) == half);
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.0f, 1003u, &changed));
	assert(garnet_audio_software_gain(&core, 0u) == 0.0f);
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.5f, 1004u, &changed));

	/* No DDC volume write, and a rescan keeps the level the user chose. */
	struct garnet_audio_hw_cmd cmd;
	assert(!garnet_audio_poll_flush(&core, 0u, 100000u, &cmd));
	(void)garnet_audio_reconcile_displays(&core, &desc, 1u);
	assert(core.devices[0].volume_scalar == 0.5f);
	/* A later successful read must not switch paths and jump in level. */
	desc.software_volume = false;
	desc.vcp_current = 100u;
	(void)garnet_audio_reconcile_displays(&core, &desc, 1u);
	assert(garnet_audio_software_gain(&core, 0u) == half);

	/* A monitor that answers keeps its own volume; the stream is untouched. */
	garnet_audio_core_init(&core, NULL);
	struct garnet_audio_display_desc hw = make_desc(0x52u, "DDC", true, true, 100u, 50u);
	(void)garnet_audio_reconcile_displays(&core, &hw, 1u);
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.25f, 1000u, &changed));
	assert(garnet_audio_software_gain(&core, 0u) == 1.0f);

	/* With DDC disabled the writes never happen, so the stream has to carry the volume. */
	struct garnet_audio_policy policy;
	garnet_audio_policy_default(&policy);
	policy.ddc_disabled = true;
	garnet_audio_core_init(&core, &policy);
	(void)garnet_audio_reconcile_displays(&core, &hw, 1u);
	assert(garnet_audio_set_volume_scalar(&core, 0u, 0.0f, 1000u, &changed));
	assert(garnet_audio_software_gain(&core, 0u) == 0.0f);

	g_tests_passed++;
}

int main(void) {
	test_software_volume_without_vcp_62();
	test_scalar_db_vcp_roundtrip();
	test_vcp_8d_mute_and_volume_up_unmute();
	test_vcp_62_zero_mute_fallback();
	test_drag_to_zero_preserves_restore_target();
	test_rapid_coalescing_and_settle_pacing();
	test_nak_circuit_breaker_and_recovery();
	test_hpd_fail_closed_and_opt_out_policy();
	test_zero_alloc_invariants();
	test_format_change_utf8_truncation_and_gpu_filter();
	test_eld_monitor_name_fallback();
	test_fb_audio_state_classification_and_modeset_recheck();
	test_ddcci_vcp_framing_and_reply_decode();

	printf("garnet-display-audio: %d/%d test suites passed\n", g_tests_passed, g_tests_passed);
	return 0;
}
