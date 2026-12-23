// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

#include "garnet_display_audio_core.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static const struct {
	uint32_t bit;
	uint32_t hz;
} k_rate_table[] = {
	{ GARNET_AUDIO_RATE_32000, 32000u },
	{ GARNET_AUDIO_RATE_44100, 44100u },
	{ GARNET_AUDIO_RATE_48000, 48000u },
	{ GARNET_AUDIO_RATE_88200, 88200u },
	{ GARNET_AUDIO_RATE_96000, 96000u },
	{ GARNET_AUDIO_RATE_176400, 176400u },
	{ GARNET_AUDIO_RATE_192000, 192000u },
};

static float clamp_scalar(float scalar) {
	if (isnan(scalar) || scalar <= 0.0f) {
		return 0.0f;
	}
	if (scalar >= 1.0f) {
		return 1.0f;
	}
	return scalar;
}

static uint32_t clamp_u32(uint32_t val, uint32_t lo, uint32_t hi) {
	if (val < lo) {
		return lo;
	}
	if (val > hi) {
		return hi;
	}
	return val;
}

static uint32_t sanitize_rate_mask(uint32_t mask) {
	const uint32_t valid_bits = GARNET_AUDIO_RATE_32000 | GARNET_AUDIO_RATE_44100 |
	                            GARNET_AUDIO_RATE_48000 | GARNET_AUDIO_RATE_88200 |
	                            GARNET_AUDIO_RATE_96000 | GARNET_AUDIO_RATE_176400 |
	                            GARNET_AUDIO_RATE_192000;
	uint32_t filtered = mask & valid_bits;
	return filtered != 0u ? filtered : (uint32_t)GARNET_AUDIO_RATE_DEFAULT_MASK;
}

static uint32_t pick_nominal_rate(uint32_t rate_mask, uint32_t requested_hz) {
	if (garnet_audio_is_rate_supported(rate_mask, requested_hz)) {
		return requested_hz;
	}
	if (garnet_audio_is_rate_supported(rate_mask, GARNET_AUDIO_DEFAULT_RATE_HZ)) {
		return GARNET_AUDIO_DEFAULT_RATE_HZ;
	}
	for (size_t i = 0; i < sizeof(k_rate_table) / sizeof(k_rate_table[0]); ++i) {
		if ((rate_mask & k_rate_table[i].bit) != 0u) {
			return k_rate_table[i].hz;
		}
	}
	return GARNET_AUDIO_DEFAULT_RATE_HZ;
}

static bool policy_allows_devices(const struct garnet_audio_policy *policy) {
	/* garnet-ddc=0 / garnet-i2c=0 only disable DDC volume/mute I/O, never PCM playback. */
	return !policy->opt_out;
}

static bool desc_is_eligible(const struct garnet_audio_display_desc *desc) {
	if (!desc->supports_speaker_volume) {
		return false;
	}
	if (desc->registry_id == 0u) {
		return false;
	}
	if (desc->vcp_max <= desc->vcp_min) {
		return false;
	}
	return true;
}

static size_t utf8_truncate_len(const char *s, size_t max_bytes) {
	const size_t len = strlen(s);
	const size_t limit = (len < max_bytes) ? len : max_bytes;
	size_t pos = 0u;
	while (pos < limit) {
		const unsigned char c = (unsigned char)s[pos];
		size_t seq_len = 1u;
		if ((c & 0x80u) == 0u) {
			seq_len = 1u;
		} else if ((c & 0xE0u) == 0xC0u && c >= 0xC2u) {
			seq_len = 2u;
		} else if ((c & 0xF0u) == 0xE0u) {
			seq_len = 3u;
		} else if ((c & 0xF8u) == 0xF0u && c <= 0xF4u) {
			seq_len = 4u;
		} else {
			break;
		}
		if (pos + seq_len > limit) {
			break;
		}
		bool valid = true;
		for (size_t i = 1u; i < seq_len; ++i) {
			if ((((unsigned char)s[pos + i]) & 0xC0u) != 0x80u) {
				valid = false;
				break;
			}
		}
		if (!valid) {
			break;
		}
		pos += seq_len;
	}
	return pos;
}

static void copy_string_bounded(char *dst, size_t dst_size, const char *src, const char *fallback) {
	if (dst == NULL || dst_size == 0u) {
		return;
	}
	const size_t max_bytes = dst_size - 1u;
	const char *chosen = (src != NULL && src[0] != '\0') ? src : fallback;
	if (chosen == NULL) {
		dst[0] = '\0';
		return;
	}
	size_t copy_len = utf8_truncate_len(chosen, max_bytes);
	if (copy_len == 0u && chosen != fallback && fallback != NULL && fallback[0] != '\0') {
		chosen = fallback;
		copy_len = utf8_truncate_len(chosen, max_bytes);
	}
	memcpy(dst, chosen, copy_len);
	dst[copy_len] = '\0';
}

static void schedule_dirty(struct garnet_audio_device_state *dev,
                           const struct garnet_audio_policy *policy, uint64_t now_ms) {
	if (dev->dirty) {
		dev->coalesced_events++;
		return;
	}

	dev->dirty = true;
	uint64_t target = now_ms + (uint64_t)policy->coalesce_window_ms;
	if (dev->last_complete_ms > 0u) {
		uint64_t settle_due = dev->last_complete_ms + (uint64_t)policy->min_interval_ms;
		if (settle_due > target) {
			target = settle_due;
		}
	}
	if (dev->backoff_until_ms > target) {
		target = dev->backoff_until_ms;
	}
	dev->due_ms = target;
}

static uint32_t effective_hw_vcp(const struct garnet_audio_device_state *dev) {
	if (!dev->supports_mute_vcp && dev->muted) {
		return dev->vcp_min;
	}
	return dev->target_vcp;
}

static bool hw_state_matches_target(const struct garnet_audio_device_state *dev) {
	if (!dev->hw_state_known) {
		return false;
	}
	if (dev->software_volume) {
		return !dev->supports_mute_vcp || dev->muted == dev->hw_mute_committed;
	}
	if (dev->supports_mute_vcp) {
		if (dev->muted != dev->hw_mute_committed) {
			return false;
		}
		if (!dev->muted && dev->target_vcp != dev->hw_vcp_committed) {
			return false;
		}
		return true;
	}
	return effective_hw_vcp(dev) == dev->hw_vcp_committed;
}

void garnet_audio_policy_default(struct garnet_audio_policy *policy) {
	if (policy == NULL) {
		return;
	}
	memset(policy, 0, sizeof(*policy));
	policy->ddc_disabled = false;
	policy->opt_out = false;
	policy->coalesce_window_ms = GARNET_AUDIO_DEFAULT_COALESCE_MS;
	policy->min_interval_ms = GARNET_AUDIO_DEFAULT_MIN_INTERVAL_MS;
	policy->min_db = GARNET_AUDIO_DEFAULT_MIN_DB;
	policy->max_db = GARNET_AUDIO_DEFAULT_MAX_DB;
}

static int boot_arg_last_flag_value(const char *boot_args, const char *key) {
	const size_t key_len = strlen(key);
	const char *p = boot_args;
	int state = -1; /* -1 = absent, 0 = explicitly 0, 1 = non-zero */
	while (*p != '\0') {
		while (*p != '\0' && isspace((unsigned char)*p)) {
			++p;
		}
		const char *start = p;
		while (*p != '\0' && !isspace((unsigned char)*p)) {
			++p;
		}
		const size_t len = (size_t)(p - start);
		if (len > key_len + 1u && memcmp(start, key, key_len) == 0 && start[key_len] == '=') {
			const char *val = start + key_len + 1u;
			const size_t vlen = len - key_len - 1u;
			if (vlen == 1u && val[0] == '0') {
				state = 0;
			} else {
				state = 1;
			}
		}
	}
	return state;
}

bool garnet_audio_parse_boot_args_disabled(const char *boot_args) {
	if (boot_args == NULL || boot_args[0] == '\0') {
		return false;
	}
	return boot_arg_last_flag_value(boot_args, "garnet-ddc") == 0 ||
	       boot_arg_last_flag_value(boot_args, "garnet-i2c") == 0;
}

static bool streq_ci(const char *a, const char *b) {
	while (*a != '\0' && *b != '\0') {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
			return false;
		}
		++a;
		++b;
	}
	return *a == '\0' && *b == '\0';
}

bool garnet_audio_parse_env_opt_out(const char *env_val) {
	if (env_val == NULL || env_val[0] == '\0') {
		return false;
	}
	return streq_ci(env_val, "0") || streq_ci(env_val, "false") || streq_ci(env_val, "no") ||
	       streq_ci(env_val, "off");
}

bool garnet_audio_is_garnet_framebuffer_class(const char *class_name) {
	if (class_name == NULL || class_name[0] == '\0') {
		return false;
	}
	return strcmp(class_name, "AMDGarnetPrimaryFramebuffer") == 0 ||
	       strcmp(class_name, "GarnetFramebuffer") == 0;
}

bool garnet_audio_is_rdna4_pci_ids(uint32_t vendor_id, uint32_t device_id) {
	if (vendor_id != 0x1002u) {
		return false;
	}
	return (device_id >= 0x7550u && device_id <= 0x755Fu) ||
	       (device_id >= 0x7590u && device_id <= 0x759Fu);
}

enum garnet_audio_fb_state garnet_audio_classify_fb_state(const char *state_str) {
	if (state_str == NULL || state_str[0] == '\0') {
		return GARNET_AUDIO_FB_STATE_INACTIVE;
	}
	if (strncmp(state_str, "active (", 8u) == 0 || strncmp(state_str, "ready (", 7u) == 0) {
		return GARNET_AUDIO_FB_STATE_READY;
	}
	if (strcmp(state_str, "inactive (modeset)") == 0 ||
	    strncmp(state_str, "inactive (modeset", 17u) == 0) {
		return GARNET_AUDIO_FB_STATE_TRANSIENT_MODESET;
	}
	return GARNET_AUDIO_FB_STATE_INACTIVE;
}

void garnet_audio_modeset_recheck_reset(struct garnet_audio_modeset_recheck *state) {
	if (state == NULL) {
		return;
	}
	state->retries_used = 0u;
	state->pending = false;
}

bool garnet_audio_modeset_recheck_next(struct garnet_audio_modeset_recheck *state,
                                       bool saw_transient_modeset, uint32_t *out_delay_ms) {
	if (out_delay_ms != NULL) {
		*out_delay_ms = 0u;
	}
	if (state == NULL) {
		return false;
	}
	if (!saw_transient_modeset) {
		state->retries_used = 0u;
		state->pending = false;
		return false;
	}
	if (state->retries_used >= (uint32_t)GARNET_AUDIO_MODESET_RETRY_MAX) {
		state->pending = false;
		return false;
	}
	state->retries_used++;
	state->pending = true;
	if (out_delay_ms != NULL) {
		*out_delay_ms = (uint32_t)GARNET_AUDIO_MODESET_RETRY_MS;
	}
	return true;
}

static uint8_t ddcci_xor_checksum(uint8_t seed, const uint8_t *buf, size_t len) {
	uint8_t chk = seed;
	for (size_t i = 0u; i < len; ++i) {
		chk ^= buf[i];
	}
	return chk;
}

void garnet_audio_ddcci_encode_get_vcp(uint8_t vcp_code, uint8_t out[5]) {
	if (out == NULL) {
		return;
	}
	out[0] = 0x51u;
	out[1] = 0x82u;
	out[2] = 0x01u;
	out[3] = vcp_code;
	out[4] = ddcci_xor_checksum(0x6Eu, out, 4u);
}

void garnet_audio_ddcci_encode_set_vcp(uint8_t vcp_code, uint16_t value, uint8_t out[7]) {
	if (out == NULL) {
		return;
	}
	out[0] = 0x51u;
	out[1] = 0x84u;
	out[2] = 0x03u;
	out[3] = vcp_code;
	out[4] = (uint8_t)((value >> 8) & 0xFFu);
	out[5] = (uint8_t)(value & 0xFFu);
	out[6] = ddcci_xor_checksum(0x6Eu, out, 6u);
}

bool garnet_audio_ddcci_decode_vcp_reply(const uint8_t *buf, size_t len, uint8_t expected_vcp,
                                         uint16_t *out_cur, uint16_t *out_max) {
	if (buf == NULL || len < 11u) {
		return false;
	}
	if (buf[0] != 0x6Eu || buf[1] != 0x88u || buf[2] != 0x02u || buf[3] != 0x00u ||
	    buf[4] != expected_vcp) {
		return false;
	}
	if (buf[10] != ddcci_xor_checksum(0x50u, buf, 10u)) {
		return false;
	}
	const uint16_t max_val = (uint16_t)(((uint16_t)buf[6] << 8) | buf[7]);
	const uint16_t cur_val = (uint16_t)(((uint16_t)buf[8] << 8) | buf[9]);
	if (max_val == 0u || cur_val > max_val) {
		return false;
	}
	if (out_cur != NULL) {
		*out_cur = cur_val;
	}
	if (out_max != NULL) {
		*out_max = max_val;
	}
	return true;
}

float garnet_audio_scalar_to_db(float scalar, float min_db, float max_db) {
	if (isnan(min_db) || isnan(max_db) || max_db <= min_db) {
		min_db = GARNET_AUDIO_DEFAULT_MIN_DB;
		max_db = GARNET_AUDIO_DEFAULT_MAX_DB;
	}
	const float s = clamp_scalar(scalar);
	return min_db + s * (max_db - min_db);
}

float garnet_audio_db_to_scalar(float db, float min_db, float max_db) {
	if (isnan(min_db) || isnan(max_db) || max_db <= min_db) {
		min_db = GARNET_AUDIO_DEFAULT_MIN_DB;
		max_db = GARNET_AUDIO_DEFAULT_MAX_DB;
	}
	if (isnan(db) || db <= min_db) {
		return 0.0f;
	}
	if (db >= max_db) {
		return 1.0f;
	}
	return clamp_scalar((db - min_db) / (max_db - min_db));
}

uint32_t garnet_audio_scalar_to_vcp(float scalar, uint32_t vcp_min, uint32_t vcp_max) {
	if (vcp_max <= vcp_min) {
		return vcp_min;
	}
	const float s = clamp_scalar(scalar);
	const double span = (double)(vcp_max - vcp_min);
	const double scaled = (double)s * span;
	const uint32_t step = (uint32_t)floor(scaled + 0.5);
	return clamp_u32(vcp_min + step, vcp_min, vcp_max);
}

float garnet_audio_vcp_to_scalar(uint32_t vcp_val, uint32_t vcp_min, uint32_t vcp_max) {
	if (vcp_max <= vcp_min) {
		return 0.0f;
	}
	const uint32_t clamped = clamp_u32(vcp_val, vcp_min, vcp_max);
	return clamp_scalar((float)((double)(clamped - vcp_min) / (double)(vcp_max - vcp_min)));
}

bool garnet_audio_decode_object_id(uint32_t obj_id, uint32_t *out_slot,
                                   enum garnet_audio_obj_kind *out_kind) {
	if (obj_id < GARNET_AUDIO_OBJ_BASE) {
		return false;
	}
	const uint32_t rel = obj_id - GARNET_AUDIO_OBJ_BASE;
	const uint32_t slot = rel / GARNET_AUDIO_OBJ_STRIDE;
	const uint32_t off = rel % GARNET_AUDIO_OBJ_STRIDE;
	if (slot >= GARNET_AUDIO_MAX_DISPLAYS) {
		return false;
	}

	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	switch (off) {
	case GARNET_AUDIO_OBJ_OFF_DEVICE:
		kind = GARNET_AUDIO_OBJ_DEVICE;
		break;
	case GARNET_AUDIO_OBJ_OFF_STREAM:
		kind = GARNET_AUDIO_OBJ_STREAM;
		break;
	case GARNET_AUDIO_OBJ_OFF_VOLUME:
		kind = GARNET_AUDIO_OBJ_VOLUME;
		break;
	case GARNET_AUDIO_OBJ_OFF_MUTE:
		kind = GARNET_AUDIO_OBJ_MUTE;
		break;
	default:
		return false;
	}

	if (out_slot != NULL) {
		*out_slot = slot;
	}
	if (out_kind != NULL) {
		*out_kind = kind;
	}
	return true;
}

bool garnet_audio_is_rate_supported(uint32_t rate_mask, uint32_t sample_rate_hz) {
	for (size_t i = 0; i < sizeof(k_rate_table) / sizeof(k_rate_table[0]); ++i) {
		if (k_rate_table[i].hz == sample_rate_hz) {
			return (rate_mask & k_rate_table[i].bit) != 0u;
		}
	}
	return false;
}

uint32_t garnet_audio_enumerate_rates(uint32_t rate_mask, uint32_t *out_rates, uint32_t max_rates) {
	uint32_t count = 0u;
	for (size_t i = 0; i < sizeof(k_rate_table) / sizeof(k_rate_table[0]); ++i) {
		if ((rate_mask & k_rate_table[i].bit) != 0u) {
			if (out_rates != NULL && count < max_rates) {
				out_rates[count] = k_rate_table[i].hz;
			}
			count++;
		}
	}
	return count;
}

static void sanitize_policy(struct garnet_audio_policy *dst, const struct garnet_audio_policy *src) {
	garnet_audio_policy_default(dst);
	if (src == NULL) {
		return;
	}
	dst->ddc_disabled = src->ddc_disabled;
	dst->opt_out = src->opt_out;
	dst->coalesce_window_ms = src->coalesce_window_ms;
	dst->min_interval_ms = src->min_interval_ms;
	if (!isnan(src->min_db) && !isnan(src->max_db) && src->max_db > src->min_db) {
		dst->min_db = src->min_db;
		dst->max_db = src->max_db;
	}
}

void garnet_audio_core_init(struct garnet_audio_core *core,
                            const struct garnet_audio_policy *policy) {
	if (core == NULL) {
		return;
	}
	memset(core, 0, sizeof(*core));
	sanitize_policy(&core->policy, policy);
}

static void clear_slot(struct garnet_audio_device_state *dev) {
	memset(dev, 0, sizeof(*dev));
}

bool garnet_audio_core_set_policy(struct garnet_audio_core *core,
                                  const struct garnet_audio_policy *policy) {
	if (core == NULL) {
		return false;
	}
	sanitize_policy(&core->policy, policy);
	if (policy_allows_devices(&core->policy)) {
		if (core->policy.ddc_disabled) {
			for (uint32_t i = 0u; i < GARNET_AUDIO_MAX_DISPLAYS; ++i) {
				if (core->devices[i].active) {
					core->devices[i].dirty = false;
				}
			}
		}
		return false;
	}
	bool topology_changed = false;
	for (uint32_t i = 0u; i < GARNET_AUDIO_MAX_DISPLAYS; ++i) {
		if (core->devices[i].active) {
			clear_slot(&core->devices[i]);
			topology_changed = true;
		}
	}
	core->active_count = 0u;
	return topology_changed;
}

static void populate_new_slot(struct garnet_audio_device_state *dev, uint32_t slot,
                              const struct garnet_audio_display_desc *desc) {
	memset(dev, 0, sizeof(*dev));
	const uint32_t base_id = GARNET_AUDIO_OBJ_BASE + slot * GARNET_AUDIO_OBJ_STRIDE;

	dev->active = true;
	dev->slot = slot;
	dev->device_object_id = base_id + GARNET_AUDIO_OBJ_OFF_DEVICE;
	dev->stream_object_id = base_id + GARNET_AUDIO_OBJ_OFF_STREAM;
	dev->volume_object_id = base_id + GARNET_AUDIO_OBJ_OFF_VOLUME;
	dev->mute_object_id = base_id + GARNET_AUDIO_OBJ_OFF_MUTE;

	dev->registry_id = desc->registry_id;
	dev->display_id = desc->display_id;
	dev->hda_endpoint_id = desc->hda_endpoint_id;
	dev->transport = desc->transport;
	copy_string_bounded(dev->name, sizeof(dev->name), desc->name, "External Display Audio");
	snprintf(dev->uid, sizeof(dev->uid), "org.garnet.display-audio.%llx",
	         (unsigned long long)desc->registry_id);

	dev->supports_mute_vcp = desc->supports_mute_vcp;
	dev->vcp_min = desc->vcp_min;
	dev->vcp_max = desc->vcp_max;

	dev->sample_rate_mask = sanitize_rate_mask(desc->sample_rate_mask);
	dev->nominal_sample_rate = pick_nominal_rate(dev->sample_rate_mask, desc->nominal_sample_rate);
	dev->max_channels = clamp_u32(desc->max_channels == 0u ? GARNET_AUDIO_MIN_CHANNELS
	                                                       : desc->max_channels,
	                              GARNET_AUDIO_MIN_CHANNELS, GARNET_AUDIO_MAX_CHANNELS);

	const uint32_t cur_vcp = clamp_u32(desc->vcp_current, desc->vcp_min, desc->vcp_max);
	dev->target_vcp = cur_vcp;
	dev->restore_vcp = (cur_vcp > desc->vcp_min) ? cur_vcp : desc->vcp_min;
	dev->volume_scalar = garnet_audio_vcp_to_scalar(cur_vcp, desc->vcp_min, desc->vcp_max);
	dev->muted = desc->initial_muted;

	dev->hw_vcp_committed = (!dev->supports_mute_vcp && dev->muted) ? dev->vcp_min : cur_vcp;
	dev->hw_mute_committed = dev->muted;
	dev->hw_state_known = true;
}

struct garnet_audio_reconcile_result
garnet_audio_reconcile_displays(struct garnet_audio_core *core,
                                const struct garnet_audio_display_desc *descs, size_t count) {
	struct garnet_audio_reconcile_result res;
	memset(&res, 0, sizeof(res));
	if (core == NULL) {
		return res;
	}

	if (!policy_allows_devices(&core->policy) || descs == NULL || count == 0u) {
		for (uint32_t i = 0u; i < GARNET_AUDIO_MAX_DISPLAYS; ++i) {
			if (core->devices[i].active) {
				clear_slot(&core->devices[i]);
				res.removed_mask |= (1u << i);
				res.topology_changed = true;
			}
		}
		core->active_count = 0u;
		res.active_count = 0u;
		return res;
	}

	bool seen_slot[GARNET_AUDIO_MAX_DISPLAYS];
	memset(seen_slot, 0, sizeof(seen_slot));

	for (size_t d = 0u; d < count; ++d) {
		const struct garnet_audio_display_desc *desc = &descs[d];
		if (!desc_is_eligible(desc)) {
			continue;
		}

		/* Deduplicate identical registry_id entries in the same snapshot. */
		int existing_slot = -1;
		for (uint32_t i = 0u; i < GARNET_AUDIO_MAX_DISPLAYS; ++i) {
			if (core->devices[i].active && core->devices[i].registry_id == desc->registry_id) {
				existing_slot = (int)i;
				break;
			}
		}

		if (existing_slot >= 0) {
			const uint32_t s = (uint32_t)existing_slot;
			if (seen_slot[s]) {
				continue;
			}
			seen_slot[s] = true;
			struct garnet_audio_device_state *dev = &core->devices[s];

			dev->display_id = desc->display_id;
			dev->hda_endpoint_id = desc->hda_endpoint_id;
			dev->transport = desc->transport;
			dev->supports_mute_vcp = desc->supports_mute_vcp;
			dev->sample_rate_mask = sanitize_rate_mask(desc->sample_rate_mask);
			if (!garnet_audio_is_rate_supported(dev->sample_rate_mask, dev->nominal_sample_rate)) {
				dev->nominal_sample_rate =
				    pick_nominal_rate(dev->sample_rate_mask, desc->nominal_sample_rate);
				res.controls_changed_mask |= (1u << s);
				res.format_changed_mask |= (1u << s);
			}
			const uint32_t new_max_channels =
			    clamp_u32(desc->max_channels == 0u ? GARNET_AUDIO_MIN_CHANNELS : desc->max_channels,
			              GARNET_AUDIO_MIN_CHANNELS, GARNET_AUDIO_MAX_CHANNELS);
			if (new_max_channels != dev->max_channels) {
				dev->max_channels = new_max_channels;
				res.format_changed_mask |= (1u << s);
			}
			copy_string_bounded(dev->name, sizeof(dev->name), desc->name,
			                    "External Display Audio");

			if (desc->vcp_min != dev->vcp_min || desc->vcp_max != dev->vcp_max) {
				dev->vcp_min = desc->vcp_min;
				dev->vcp_max = desc->vcp_max;
				dev->target_vcp = clamp_u32(dev->target_vcp, dev->vcp_min, dev->vcp_max);
				dev->restore_vcp = clamp_u32(dev->restore_vcp, dev->vcp_min, dev->vcp_max);
				dev->volume_scalar =
				    garnet_audio_vcp_to_scalar(dev->target_vcp, dev->vcp_min, dev->vcp_max);
				res.controls_changed_mask |= (1u << s);
			}

			/* Sync external hardware changes when no local write is pending or in flight. */
			if (!dev->dirty && !dev->in_flight) {
				const uint32_t ext_vcp = clamp_u32(desc->vcp_current, dev->vcp_min, dev->vcp_max);
				if (garnet_audio_sync_external_vcp(core, s, ext_vcp, desc->supports_mute_vcp,
				                                   desc->initial_muted)) {
					res.controls_changed_mask |= (1u << s);
				}
			}
			continue;
		}

		/* Allocate first free slot for newly plugged eligible display. */
		int free_slot = -1;
		for (uint32_t i = 0u; i < GARNET_AUDIO_MAX_DISPLAYS; ++i) {
			if (!core->devices[i].active) {
				free_slot = (int)i;
				break;
			}
		}
		if (free_slot < 0) {
			continue;
		}

		const uint32_t s = (uint32_t)free_slot;
		populate_new_slot(&core->devices[s], s, desc);
		/* Chosen once per plug: switching paths later would jump in level. */
		if (desc->software_volume || core->policy.ddc_disabled) {
			struct garnet_audio_device_state *added = &core->devices[s];
			added->software_volume = true;
			added->volume_scalar = 1.0f;
			added->target_vcp = added->vcp_max;
			added->restore_vcp = added->vcp_max;
		}
		seen_slot[s] = true;
		res.added_mask |= (1u << s);
		res.topology_changed = true;
	}

	uint32_t active_count = 0u;
	for (uint32_t i = 0u; i < GARNET_AUDIO_MAX_DISPLAYS; ++i) {
		if (core->devices[i].active && !seen_slot[i]) {
			clear_slot(&core->devices[i]);
			res.removed_mask |= (1u << i);
			res.topology_changed = true;
		} else if (core->devices[i].active) {
			active_count++;
		}
	}

	core->active_count = active_count;
	res.active_count = active_count;
	return res;
}

uint32_t garnet_audio_active_device_ids(const struct garnet_audio_core *core, uint32_t *out_ids,
                                        uint32_t max_ids) {
	if (core == NULL) {
		return 0u;
	}
	uint32_t count = 0u;
	for (uint32_t i = 0u; i < GARNET_AUDIO_MAX_DISPLAYS; ++i) {
		if (core->devices[i].active) {
			if (out_ids != NULL && count < max_ids) {
				out_ids[count] = core->devices[i].device_object_id;
			}
			count++;
		}
	}
	return count;
}

const struct garnet_audio_device_state *
garnet_audio_find_device_by_slot(const struct garnet_audio_core *core, uint32_t slot) {
	if (core == NULL || slot >= GARNET_AUDIO_MAX_DISPLAYS || !core->devices[slot].active) {
		return NULL;
	}
	return &core->devices[slot];
}

const struct garnet_audio_device_state *
garnet_audio_find_device_by_uid(const struct garnet_audio_core *core, const char *uid) {
	if (core == NULL || uid == NULL || uid[0] == '\0') {
		return NULL;
	}
	for (uint32_t i = 0u; i < GARNET_AUDIO_MAX_DISPLAYS; ++i) {
		if (core->devices[i].active && strcmp(core->devices[i].uid, uid) == 0) {
			return &core->devices[i];
		}
	}
	return NULL;
}

bool garnet_audio_set_volume_scalar(struct garnet_audio_core *core, uint32_t slot, float scalar,
                                    uint64_t now_ms, bool *out_mute_changed) {
	if (out_mute_changed != NULL) {
		*out_mute_changed = false;
	}
	if (core == NULL || slot >= GARNET_AUDIO_MAX_DISPLAYS || !core->devices[slot].active ||
	    isnan(scalar)) {
		return false;
	}

	struct garnet_audio_device_state *dev = &core->devices[slot];
	const float clamped = clamp_scalar(scalar);
	const float prev_scalar = dev->volume_scalar;
	const uint32_t prev_vcp = dev->target_vcp;
	const uint32_t new_vcp = garnet_audio_scalar_to_vcp(clamped, dev->vcp_min, dev->vcp_max);

	dev->volume_scalar = clamped;
	dev->target_vcp = new_vcp;

	/* Preserve restore_vcp when dragging to 0.0 so a later unmute recovers the last audible level. */
	if (new_vcp > dev->vcp_min) {
		dev->restore_vcp = new_vcp;
	}

	/* Raising volume while muted unmutes cleanly. */
	if (dev->muted && new_vcp > dev->vcp_min && (clamped > prev_scalar || new_vcp > prev_vcp)) {
		dev->muted = false;
		if (out_mute_changed != NULL) {
			*out_mute_changed = true;
		}
	}

	if (!hw_state_matches_target(dev)) {
		schedule_dirty(dev, &core->policy, now_ms);
	} else if (dev->dirty && !dev->in_flight) {
		dev->dirty = false;
	}

	return true;
}

float garnet_audio_software_gain(const struct garnet_audio_core *core, uint32_t slot) {
	if (core == NULL || slot >= GARNET_AUDIO_MAX_DISPLAYS || !core->devices[slot].active ||
	    !core->devices[slot].software_volume) {
		return 1.0f;
	}
	const struct garnet_audio_device_state *dev = &core->devices[slot];
	if (dev->muted || !(dev->volume_scalar > 0.0f)) {
		return 0.0f;
	}
	const float db = garnet_audio_scalar_to_db(dev->volume_scalar, core->policy.min_db,
	                                           core->policy.max_db);
	return powf(10.0f, db / 20.0f);
}

bool garnet_audio_set_volume_db(struct garnet_audio_core *core, uint32_t slot, float db,
                                uint64_t now_ms, bool *out_mute_changed) {
	if (core == NULL || isnan(db)) {
		if (out_mute_changed != NULL) {
			*out_mute_changed = false;
		}
		return false;
	}
	const float scalar = garnet_audio_db_to_scalar(db, core->policy.min_db, core->policy.max_db);
	return garnet_audio_set_volume_scalar(core, slot, scalar, now_ms, out_mute_changed);
}

bool garnet_audio_set_mute(struct garnet_audio_core *core, uint32_t slot, bool mute,
                           uint64_t now_ms, bool *out_volume_changed) {
	if (out_volume_changed != NULL) {
		*out_volume_changed = false;
	}
	if (core == NULL || slot >= GARNET_AUDIO_MAX_DISPLAYS || !core->devices[slot].active) {
		return false;
	}

	struct garnet_audio_device_state *dev = &core->devices[slot];
	const bool was_muted = dev->muted;

	if (mute) {
		if (dev->target_vcp > dev->vcp_min) {
			dev->restore_vcp = dev->target_vcp;
		}
		dev->muted = true;
	} else {
		dev->muted = false;
		if (was_muted && dev->target_vcp == dev->vcp_min && dev->restore_vcp > dev->vcp_min) {
			dev->target_vcp = dev->restore_vcp;
			dev->volume_scalar =
			    garnet_audio_vcp_to_scalar(dev->target_vcp, dev->vcp_min, dev->vcp_max);
			if (out_volume_changed != NULL) {
				*out_volume_changed = true;
			}
		}
	}

	if (!hw_state_matches_target(dev)) {
		schedule_dirty(dev, &core->policy, now_ms);
	} else if (dev->dirty && !dev->in_flight) {
		dev->dirty = false;
	}

	return true;
}

bool garnet_audio_set_nominal_sample_rate(struct garnet_audio_core *core, uint32_t slot,
                                          uint32_t sample_rate_hz) {
	if (core == NULL || slot >= GARNET_AUDIO_MAX_DISPLAYS || !core->devices[slot].active) {
		return false;
	}
	struct garnet_audio_device_state *dev = &core->devices[slot];
	if (!garnet_audio_is_rate_supported(dev->sample_rate_mask, sample_rate_hz)) {
		return false;
	}
	dev->nominal_sample_rate = sample_rate_hz;
	return true;
}

bool garnet_audio_sync_external_vcp(struct garnet_audio_core *core, uint32_t slot, uint32_t vcp_val,
                                    bool has_mute_val, bool muted) {
	if (core == NULL || slot >= GARNET_AUDIO_MAX_DISPLAYS || !core->devices[slot].active) {
		return false;
	}
	struct garnet_audio_device_state *dev = &core->devices[slot];
	if (dev->dirty || dev->in_flight) {
		return false;
	}

	const uint32_t clamped = clamp_u32(vcp_val, dev->vcp_min, dev->vcp_max);
	bool changed = false;

	if (has_mute_val && dev->supports_mute_vcp) {
		if (dev->muted != muted) {
			dev->muted = muted;
			changed = true;
		}
		dev->hw_mute_committed = muted;
	}

	/* The stream carries the volume, so a monitor reading says nothing about it. */
	if (dev->software_volume) {
		return changed;
	}

	/* In 0x62=0 fallback mode, a committed 0 while muted matches our own muted floor. */
	const bool keep_muted_floor = (!dev->supports_mute_vcp && dev->muted && clamped == dev->vcp_min);
	if (!keep_muted_floor) {
		if (dev->target_vcp != clamped) {
			dev->target_vcp = clamped;
			dev->volume_scalar = garnet_audio_vcp_to_scalar(clamped, dev->vcp_min, dev->vcp_max);
			if (clamped > dev->vcp_min) {
				dev->restore_vcp = clamped;
			}
			changed = true;
		}
		if (!dev->supports_mute_vcp && dev->muted && clamped > dev->vcp_min) {
			dev->muted = false;
			changed = true;
		}
	}

	dev->hw_vcp_committed = clamped;
	dev->hw_state_known = true;
	return changed;
}

bool garnet_audio_poll_flush(struct garnet_audio_core *core, uint32_t slot, uint64_t now_ms,
                             struct garnet_audio_hw_cmd *out_cmd) {
	if (core == NULL || out_cmd == NULL || slot >= GARNET_AUDIO_MAX_DISPLAYS ||
	    !core->devices[slot].active) {
		return false;
	}

	struct garnet_audio_device_state *dev = &core->devices[slot];
	if (core->policy.ddc_disabled) {
		dev->dirty = false;
		return false;
	}
	if (!dev->dirty || dev->in_flight) {
		return false;
	}
	if (now_ms < dev->due_ms || now_ms < dev->backoff_until_ms) {
		return false;
	}

	memset(out_cmd, 0, sizeof(*out_cmd));
	out_cmd->slot = slot;
	out_cmd->registry_id = dev->registry_id;

	if (dev->supports_mute_vcp) {
		const bool need_mute = !dev->hw_state_known || (dev->muted != dev->hw_mute_committed);
		/* Skip VCP 0x62 while muted because many monitor firmwares auto-unmute on 0x62 writes. */
		const bool need_vol =
		    !dev->software_volume && !dev->muted && (!dev->hw_state_known || (dev->target_vcp != dev->hw_vcp_committed));

		if (!need_mute && !need_vol) {
			dev->dirty = false;
			return false;
		}

		out_cmd->write_mute = need_mute;
		out_cmd->mute_vcp_value = dev->muted ? GARNET_AUDIO_VCP_MUTE_ON : GARNET_AUDIO_VCP_MUTE_OFF;
		out_cmd->write_volume = need_vol;
		out_cmd->volume_vcp_value = dev->target_vcp;
		out_cmd->used_volume_mute_fallback = false;
	} else {
		const uint32_t eff_vcp = effective_hw_vcp(dev);
		const bool need_vol = !dev->hw_state_known || (eff_vcp != dev->hw_vcp_committed);
		if (!need_vol) {
			dev->dirty = false;
			return false;
		}

		out_cmd->write_mute = false;
		out_cmd->write_volume = true;
		out_cmd->volume_vcp_value = eff_vcp;
		out_cmd->used_volume_mute_fallback = dev->muted;
	}

	dev->dirty = false;
	dev->in_flight = true;
	dev->last_dispatch_ms = now_ms;
	dev->pending_wrote_mute = out_cmd->write_mute;
	dev->pending_mute_sent = dev->muted;
	dev->pending_wrote_volume = out_cmd->write_volume;
	dev->pending_vcp_sent = out_cmd->volume_vcp_value;
	dev->hw_writes_dispatched++;
	return true;
}

uint64_t garnet_audio_next_due_ms(const struct garnet_audio_core *core, uint64_t now_ms,
                                  bool *out_has_pending) {
	if (out_has_pending != NULL) {
		*out_has_pending = false;
	}
	if (core == NULL) {
		return 0u;
	}

	bool found = false;
	uint64_t earliest = 0u;
	for (uint32_t i = 0u; i < GARNET_AUDIO_MAX_DISPLAYS; ++i) {
		const struct garnet_audio_device_state *dev = &core->devices[i];
		if (!dev->active || !dev->dirty || dev->in_flight) {
			continue;
		}
		uint64_t due = dev->due_ms;
		if (dev->backoff_until_ms > due) {
			due = dev->backoff_until_ms;
		}
		if (due < now_ms) {
			due = now_ms;
		}
		if (!found || due < earliest) {
			earliest = due;
			found = true;
		}
	}

	if (out_has_pending != NULL) {
		*out_has_pending = found;
	}
	return found ? earliest : 0u;
}

void garnet_audio_complete_flush(struct garnet_audio_core *core, uint32_t slot, uint64_t now_ms,
                                 bool success) {
	if (core == NULL || slot >= GARNET_AUDIO_MAX_DISPLAYS || !core->devices[slot].active) {
		return;
	}

	struct garnet_audio_device_state *dev = &core->devices[slot];
	if (!dev->in_flight) {
		return;
	}

	dev->in_flight = false;
	dev->last_complete_ms = now_ms;

	if (success) {
		if (dev->pending_wrote_volume) {
			dev->hw_vcp_committed = dev->pending_vcp_sent;
		}
		if (dev->pending_wrote_mute) {
			dev->hw_mute_committed = dev->pending_mute_sent;
		}
		dev->hw_state_known = true;
		dev->consecutive_failures = 0u;
		dev->backoff_until_ms = 0u;
	} else {
		dev->consecutive_failures++;
		if (dev->consecutive_failures >= GARNET_AUDIO_NAK_BREAKER_LIMIT) {
			uint32_t shift = dev->consecutive_failures - GARNET_AUDIO_NAK_BREAKER_LIMIT;
			if (shift > 5u) {
				shift = 5u;
			}
			uint64_t backoff = (uint64_t)GARNET_AUDIO_NAK_BACKOFF_BASE_MS << shift;
			if (backoff > (uint64_t)GARNET_AUDIO_NAK_BACKOFF_MAX_MS) {
				backoff = (uint64_t)GARNET_AUDIO_NAK_BACKOFF_MAX_MS;
			}
			dev->backoff_until_ms = now_ms + backoff;
		}
	}

	if (!hw_state_matches_target(dev)) {
		dev->dirty = true;
		uint64_t next_due = now_ms + (uint64_t)core->policy.min_interval_ms;
		if (dev->backoff_until_ms > next_due) {
			next_due = dev->backoff_until_ms;
		}
		dev->due_ms = next_due;
	} else {
		dev->dirty = false;
	}
}
