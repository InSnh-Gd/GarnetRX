// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

#ifndef GARNET_DISPLAY_AUDIO_CORE_H
#define GARNET_DISPLAY_AUDIO_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	GARNET_AUDIO_MAX_DISPLAYS = 8u,
	GARNET_AUDIO_NAME_MAX = 64u,
	GARNET_AUDIO_UID_MAX = 64u,

	GARNET_AUDIO_VCP_SPEAKER_VOLUME = 0x62u,
	GARNET_AUDIO_VCP_MUTE = 0x8Du,
	GARNET_AUDIO_VCP_MUTE_ON = 0x01u,
	GARNET_AUDIO_VCP_MUTE_OFF = 0x02u,

	GARNET_AUDIO_DEFAULT_COALESCE_MS = 16u,
	GARNET_AUDIO_DEFAULT_MIN_INTERVAL_MS = 50u,
	GARNET_AUDIO_NAK_BREAKER_LIMIT = 3u,
	GARNET_AUDIO_NAK_BACKOFF_BASE_MS = 5000u,
	GARNET_AUDIO_NAK_BACKOFF_MAX_MS = 120000u,
	GARNET_AUDIO_MODESET_RETRY_MS = 250u,
	GARNET_AUDIO_MODESET_RETRY_MAX = 16u,

	/* Deterministic CoreAudio AudioObjectID stride per active display slot. */
	GARNET_AUDIO_OBJ_BASE = 0x100u,
	GARNET_AUDIO_OBJ_STRIDE = 0x10u,
	GARNET_AUDIO_OBJ_OFF_DEVICE = 0u,
	GARNET_AUDIO_OBJ_OFF_STREAM = 1u,
	GARNET_AUDIO_OBJ_OFF_VOLUME = 2u,
	GARNET_AUDIO_OBJ_OFF_MUTE = 3u,

	GARNET_AUDIO_MIN_CHANNELS = 2u,
	GARNET_AUDIO_MAX_CHANNELS = 8u,
	GARNET_AUDIO_DEFAULT_RATE_HZ = 48000u,
};

#define GARNET_AUDIO_DEFAULT_MIN_DB (-60.0f)
#define GARNET_AUDIO_DEFAULT_MAX_DB (0.0f)

enum garnet_audio_rate_bits {
	GARNET_AUDIO_RATE_32000 = (1u << 0),
	GARNET_AUDIO_RATE_44100 = (1u << 1),
	GARNET_AUDIO_RATE_48000 = (1u << 2),
	GARNET_AUDIO_RATE_88200 = (1u << 3),
	GARNET_AUDIO_RATE_96000 = (1u << 4),
	GARNET_AUDIO_RATE_176400 = (1u << 5),
	GARNET_AUDIO_RATE_192000 = (1u << 6),
	GARNET_AUDIO_RATE_DEFAULT_MASK = GARNET_AUDIO_RATE_44100 | GARNET_AUDIO_RATE_48000 |
	                                 GARNET_AUDIO_RATE_96000 | GARNET_AUDIO_RATE_192000,
};

enum garnet_audio_transport_kind {
	GARNET_AUDIO_TRANSPORT_VIRTUAL = 0u,
	GARNET_AUDIO_TRANSPORT_DISPLAYPORT = 1u,
	GARNET_AUDIO_TRANSPORT_HDMI = 2u,
};

enum garnet_audio_obj_kind {
	GARNET_AUDIO_OBJ_NONE = 0u,
	GARNET_AUDIO_OBJ_DEVICE = 1u,
	GARNET_AUDIO_OBJ_STREAM = 2u,
	GARNET_AUDIO_OBJ_VOLUME = 3u,
	GARNET_AUDIO_OBJ_MUTE = 4u,
};

enum garnet_audio_fb_state {
	GARNET_AUDIO_FB_STATE_INACTIVE = 0u,
	GARNET_AUDIO_FB_STATE_READY = 1u,
	GARNET_AUDIO_FB_STATE_TRANSIENT_MODESET = 2u,
};

struct garnet_audio_modeset_recheck {
	uint32_t retries_used;
	bool pending;
};

struct garnet_audio_policy {
	bool ddc_disabled;
	bool opt_out;
	uint32_t coalesce_window_ms;
	uint32_t min_interval_ms;
	float min_db;
	float max_db;
};

struct garnet_audio_display_desc {
	uint64_t registry_id;
	uint32_t display_id;
	uint32_t hda_endpoint_id;
	uint32_t transport;
	char name[GARNET_AUDIO_NAME_MAX];
	bool supports_speaker_volume;
	bool supports_mute_vcp;
	/* The monitor did not answer VCP 0x62, so volume is applied to the PCM stream. */
	bool software_volume;
	uint32_t vcp_min;
	uint32_t vcp_max;
	uint32_t vcp_current;
	bool initial_muted;
	uint32_t sample_rate_mask;
	uint32_t nominal_sample_rate;
	uint32_t max_channels;
};

struct garnet_audio_hw_cmd {
	uint32_t slot;
	uint64_t registry_id;
	bool write_mute;
	uint32_t mute_vcp_value;
	bool write_volume;
	uint32_t volume_vcp_value;
	bool used_volume_mute_fallback;
};

struct garnet_audio_reconcile_result {
	bool topology_changed;
	uint32_t active_count;
	uint32_t added_mask;
	uint32_t removed_mask;
	uint32_t controls_changed_mask;
	uint32_t format_changed_mask;
};

struct garnet_audio_device_state {
	bool active;
	uint32_t slot;
	uint32_t device_object_id;
	uint32_t stream_object_id;
	uint32_t volume_object_id;
	uint32_t mute_object_id;

	uint64_t registry_id;
	uint32_t display_id;
	uint32_t hda_endpoint_id;
	uint32_t transport;
	char name[GARNET_AUDIO_NAME_MAX];
	char uid[GARNET_AUDIO_UID_MAX];

	bool supports_mute_vcp;
	bool software_volume;
	uint32_t vcp_min;
	uint32_t vcp_max;
	uint32_t sample_rate_mask;
	uint32_t nominal_sample_rate;
	uint32_t max_channels;

	float volume_scalar;
	uint32_t target_vcp;
	uint32_t restore_vcp;
	bool muted;

	uint32_t hw_vcp_committed;
	bool hw_mute_committed;
	bool hw_state_known;

	bool dirty;
	bool in_flight;
	uint64_t due_ms;
	uint64_t last_dispatch_ms;
	uint64_t last_complete_ms;

	uint32_t pending_vcp_sent;
	bool pending_mute_sent;
	bool pending_wrote_volume;
	bool pending_wrote_mute;

	uint32_t consecutive_failures;
	uint64_t backoff_until_ms;
	uint64_t coalesced_events;
	uint64_t hw_writes_dispatched;
};

struct garnet_audio_core {
	struct garnet_audio_policy policy;
	struct garnet_audio_device_state devices[GARNET_AUDIO_MAX_DISPLAYS];
	uint32_t active_count;
};

void garnet_audio_policy_default(struct garnet_audio_policy *policy);
bool garnet_audio_parse_boot_args_disabled(const char *boot_args);
bool garnet_audio_parse_env_opt_out(const char *env_val);
bool garnet_audio_is_garnet_framebuffer_class(const char *class_name);
bool garnet_audio_is_rdna4_pci_ids(uint32_t vendor_id, uint32_t device_id);
enum garnet_audio_fb_state garnet_audio_classify_fb_state(const char *state_str);
void garnet_audio_modeset_recheck_reset(struct garnet_audio_modeset_recheck *state);
bool garnet_audio_modeset_recheck_next(struct garnet_audio_modeset_recheck *state,
                                       bool saw_transient_modeset, uint32_t *out_delay_ms);

void garnet_audio_ddcci_encode_get_vcp(uint8_t vcp_code, uint8_t out[5]);
void garnet_audio_ddcci_encode_set_vcp(uint8_t vcp_code, uint16_t value, uint8_t out[7]);
bool garnet_audio_ddcci_decode_vcp_reply(const uint8_t *buf, size_t len, uint8_t expected_vcp,
                                         uint16_t *out_cur, uint16_t *out_max);

float garnet_audio_scalar_to_db(float scalar, float min_db, float max_db);
float garnet_audio_db_to_scalar(float db, float min_db, float max_db);
uint32_t garnet_audio_scalar_to_vcp(float scalar, uint32_t vcp_min, uint32_t vcp_max);
float garnet_audio_vcp_to_scalar(uint32_t vcp_val, uint32_t vcp_min, uint32_t vcp_max);

bool garnet_audio_decode_object_id(uint32_t obj_id, uint32_t *out_slot,
                                   enum garnet_audio_obj_kind *out_kind);

bool garnet_audio_is_rate_supported(uint32_t rate_mask, uint32_t sample_rate_hz);
uint32_t garnet_audio_enumerate_rates(uint32_t rate_mask, uint32_t *out_rates, uint32_t max_rates);

void garnet_audio_core_init(struct garnet_audio_core *core,
                            const struct garnet_audio_policy *policy);
bool garnet_audio_core_set_policy(struct garnet_audio_core *core,
                                  const struct garnet_audio_policy *policy);

struct garnet_audio_reconcile_result
garnet_audio_reconcile_displays(struct garnet_audio_core *core,
                                const struct garnet_audio_display_desc *descs, size_t count);

uint32_t garnet_audio_active_device_ids(const struct garnet_audio_core *core, uint32_t *out_ids,
                                        uint32_t max_ids);
const struct garnet_audio_device_state *
garnet_audio_find_device_by_slot(const struct garnet_audio_core *core, uint32_t slot);
const struct garnet_audio_device_state *
garnet_audio_find_device_by_uid(const struct garnet_audio_core *core, const char *uid);

bool garnet_audio_set_volume_scalar(struct garnet_audio_core *core, uint32_t slot, float scalar,
                                    uint64_t now_ms, bool *out_mute_changed);
/* Linear PCM gain for the slot; 1.0 when the monitor handles volume itself. */
float garnet_audio_software_gain(const struct garnet_audio_core *core, uint32_t slot);
bool garnet_audio_set_volume_db(struct garnet_audio_core *core, uint32_t slot, float db,
                                uint64_t now_ms, bool *out_mute_changed);
bool garnet_audio_set_mute(struct garnet_audio_core *core, uint32_t slot, bool mute,
                           uint64_t now_ms, bool *out_volume_changed);
bool garnet_audio_set_nominal_sample_rate(struct garnet_audio_core *core, uint32_t slot,
                                          uint32_t sample_rate_hz);

bool garnet_audio_sync_external_vcp(struct garnet_audio_core *core, uint32_t slot, uint32_t vcp_val,
                                    bool has_mute_val, bool muted);

bool garnet_audio_poll_flush(struct garnet_audio_core *core, uint32_t slot, uint64_t now_ms,
                             struct garnet_audio_hw_cmd *out_cmd);
uint64_t garnet_audio_next_due_ms(const struct garnet_audio_core *core, uint64_t now_ms,
                                  bool *out_has_pending);
void garnet_audio_complete_flush(struct garnet_audio_core *core, uint32_t slot, uint64_t now_ms,
                                 bool success);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_DISPLAY_AUDIO_CORE_H */
