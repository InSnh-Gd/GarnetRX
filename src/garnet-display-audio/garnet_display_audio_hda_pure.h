// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// Pure real-time helpers shared by the HAL plug-in and host tests: CoreAudio
// float32 -> HDA int16 conversion into the cyclic PCM ring and a seqlock read
// of the kernel telemetry page.

#ifndef GARNET_DISPLAY_AUDIO_HDA_PURE_H
#define GARNET_DISPLAY_AUDIO_HDA_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "GarnetHDAUABI.h"

static inline uint32_t garnet_hda_even_channels(uint32_t channels) {
	if (channels > 8u) {
		channels = 8u;
	}
	channels &= ~1u;
	return (channels < 2u) ? 2u : channels;
}

static inline uint32_t garnet_hda_buffer_frames_for_channels(uint32_t channels) {
	const uint32_t even_ch = garnet_hda_even_channels(channels);
	return kGarnetHDAUPcmBufferBytes / (even_ch * 2u);
}

static inline int16_t garnet_hda_float_to_s16(float value) {
	if (value != value) {
		return 0; // NaN is silence, not a full-scale click
	}
	if (!(value > -1.0f)) {
		return INT16_MIN;
	}
	if (value >= 1.0f) {
		return INT16_MAX;
	}
	return (int16_t)(value * 32767.0f);
}

static inline uint32_t garnet_hda_ring_offset(uint64_t sample_time, uint32_t frames) {
	return (frames == 0u) ? 0u : (uint32_t)(sample_time % (uint64_t)frames);
}

// Zero up to `dst_frames` skipped frames starting at `offset` in the cyclic ring
// so an IO overload gap cannot replay stale samples on the next DMA pass.
static inline uint32_t garnet_hda_zero_pcm(int16_t *dst, uint32_t dst_frames,
                                           uint32_t offset, uint32_t frames,
                                           uint32_t dst_channels) {
	if (dst == NULL || dst_frames == 0u || dst_channels == 0u || frames == 0u) {
		return 0u;
	}
	if (frames > dst_frames) {
		frames = dst_frames;
	}
	offset %= dst_frames;
	const uint32_t first = (frames <= dst_frames - offset) ? frames : (dst_frames - offset);
	memset(dst + (size_t)offset * dst_channels, 0, (size_t)first * dst_channels * sizeof(int16_t));
	if (frames > first) {
		memset(dst, 0, (size_t)(frames - first) * dst_channels * sizeof(int16_t));
	}
	return frames;
}

// CoreAudio AudioChannelLabel of each HDMI/DP slot. The driver declares CTA-861
// channel allocations 0x03, 0x0b and 0x13, which all start FL FR LFE FC.
static inline uint32_t garnet_hda_channel_label(uint32_t index) {
	static const uint32_t labels[8] = {
		1u,  /* Left */
		2u,  /* Right */
		4u,  /* LFEScreen */
		3u,  /* Center */
		5u,  /* LeftSurround */
		6u,  /* RightSurround */
		33u, /* RearSurroundLeft */
		34u, /* RearSurroundRight */
	};
	return index < 8u ? labels[index] : 0xffffffffu; /* Unknown */
}

// Per-frame gain change that crosses the full range in 5 ms.
static inline float garnet_hda_volume_ramp_step(uint32_t sample_rate_hz) {
	return 1.0f / ((float)(sample_rate_hz ? sample_rate_hz : 48000u) * 0.005f);
}

// Convert interleaved float32 frames into the 16-bit cyclic HDA buffer at
// `offset`. Writes wrap around the ring. Missing source channels are silenced;
// extra source channels are discarded. Returns the number of frames written.
// `*gain` moves toward `target` by at most `step` per frame; a gain of zero
// writes exact silence.
static inline uint32_t garnet_hda_write_pcm_gain(int16_t *dst, uint32_t dst_frames,
                                                 uint32_t offset, const float *src,
                                                 uint32_t frames, uint32_t src_channels,
                                                 uint32_t dst_channels, float *gain,
                                                 float target, float step) {
	if (dst == NULL || src == NULL || dst_frames == 0u || dst_channels == 0u) {
		return 0u;
	}
	if (offset >= dst_frames) {
		offset %= dst_frames;
	}
	uint32_t pos = offset;
	float g = *gain;
	for (uint32_t i = 0u; i < frames; ++i) {
		if (g < target) {
			g = (target - g > step) ? g + step : target;
		} else if (g > target) {
			g = (g - target > step) ? g - step : target;
		}
		int16_t *out = dst + (size_t)pos * dst_channels;
		const float *in = src + (size_t)i * src_channels;
		for (uint32_t c = 0u; c < dst_channels; ++c) {
			out[c] = (c < src_channels && g != 0.0f) ? garnet_hda_float_to_s16(in[c] * g) : 0;
		}
		pos++;
		if (pos >= dst_frames) {
			pos = 0u;
		}
	}
	*gain = g;
	return frames;
}

static inline uint32_t garnet_hda_write_pcm(int16_t *dst, uint32_t dst_frames,
                                            uint32_t offset, const float *src,
                                            uint32_t frames, uint32_t src_channels,
                                            uint32_t dst_channels) {
	float unity = 1.0f;
	return garnet_hda_write_pcm_gain(dst, dst_frames, offset, src, frames, src_channels,
	                                 dst_channels, &unity, 1.0f, 0.0f);
}

struct garnet_hda_control_snapshot {
	uint32_t generation;
	uint32_t stream_state;
	uint32_t lpib_bytes;
	uint32_t play_frame;
	uint32_t stream_status;
	uint32_t errors;
	uint64_t play_sample_time;
	uint64_t play_host_time;
	uint64_t frames_played;
	uint64_t total_wraps;
	uint64_t zero_sample_time;
	uint64_t zero_host_time;
};

// Read a consistent telemetry snapshot. Returns false if a writer is in
// progress after several attempts; the caller keeps its previous anchor.
static inline bool garnet_hda_control_read(
    const volatile struct garnet_hda_control *control,
    struct garnet_hda_control_snapshot *out) {
	if (control == NULL || out == NULL) {
		return false;
	}
	// The writer holds the page for a few hundred nanoseconds. Giving up sooner makes the caller
	// switch to its own clock, which the HAL hears as a jump.
	for (uint32_t attempt = 0u; attempt < 256u; ++attempt) {
		const uint32_t seq1 = __atomic_load_n(&control->seq, __ATOMIC_ACQUIRE);
		if ((seq1 & 1u) != 0u) {
#if defined(__x86_64__) || defined(__i386__)
			__builtin_ia32_pause();
#endif
			continue;
		}
		struct garnet_hda_control_snapshot snap;
		snap.generation = __atomic_load_n(&control->generation, __ATOMIC_RELAXED);
		snap.stream_state = __atomic_load_n(&control->stream_state, __ATOMIC_RELAXED);
		snap.lpib_bytes = __atomic_load_n(&control->lpib_bytes, __ATOMIC_RELAXED);
		snap.play_frame = __atomic_load_n(&control->play_frame, __ATOMIC_RELAXED);
		snap.stream_status = __atomic_load_n(&control->stream_status, __ATOMIC_RELAXED);
		snap.errors = __atomic_load_n(&control->errors, __ATOMIC_RELAXED);
		snap.play_sample_time = __atomic_load_n(&control->play_sample_time, __ATOMIC_RELAXED);
		snap.play_host_time = __atomic_load_n(&control->play_host_time, __ATOMIC_RELAXED);
		snap.frames_played = __atomic_load_n(&control->frames_played, __ATOMIC_RELAXED);
		snap.total_wraps = __atomic_load_n(&control->total_wraps, __ATOMIC_RELAXED);
		snap.zero_sample_time = __atomic_load_n(&control->zero_sample_time, __ATOMIC_RELAXED);
		snap.zero_host_time = __atomic_load_n(&control->zero_host_time, __ATOMIC_RELAXED);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		const uint32_t seq2 = __atomic_load_n(&control->seq, __ATOMIC_ACQUIRE);
		if (seq1 == seq2) {
			*out = snap;
			return true;
		}
	}
	return false;
}

#endif /* GARNET_DISPLAY_AUDIO_HDA_PURE_H */
