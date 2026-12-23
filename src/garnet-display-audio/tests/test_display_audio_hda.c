// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// Host tests for the real-time HDA PCM helpers: clipping conversion, cyclic
// ring placement, channel handling, and the control-page seqlock reader.

#include "../garnet_display_audio_hda_pure.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

static void test_float_conversion(void) {
	assert(garnet_hda_float_to_s16(0.0f) == 0);
	assert(garnet_hda_float_to_s16(0.5f) == 16383);
	assert(garnet_hda_float_to_s16(-0.5f) == -16383);
	assert(garnet_hda_float_to_s16(1.0f) == INT16_MAX);
	assert(garnet_hda_float_to_s16(2.0f) == INT16_MAX);
	assert(garnet_hda_float_to_s16(-1.0f) == INT16_MIN);
	assert(garnet_hda_float_to_s16(-2.0f) == INT16_MIN);
	assert(garnet_hda_float_to_s16(NAN) == INT16_MIN);
}

static void test_ring_offset(void) {
	assert(garnet_hda_ring_offset(0u, 4096u) == 0u);
	assert(garnet_hda_ring_offset(512u, 4096u) == 512u);
	assert(garnet_hda_ring_offset(4096u, 4096u) == 0u);
	assert(garnet_hda_ring_offset(5000u, 4096u) == 904u);
	assert(garnet_hda_ring_offset(12345u, 0u) == 0u);
}

static void test_pcm_write_wrap_and_channels(void) {
	int16_t dst[8u * 2u];
	memset(dst, 0x5A, sizeof(dst));
	const float src[3u * 2u] = {
		1.0f, -1.0f,
		0.5f, -0.5f,
		0.0f, 0.25f,
	};
	assert(garnet_hda_write_pcm(dst, 8u, 7u, src, 3u, 2u, 2u) == 3u);
	// Frame 0 wraps to ring frame 7, frame 1 to 0, frame 2 to 1.
	assert(dst[7u * 2u + 0u] == INT16_MAX);
	assert(dst[7u * 2u + 1u] == INT16_MIN);
	assert(dst[0u * 2u + 0u] == 16383);
	assert(dst[0u * 2u + 1u] == -16383);
	assert(dst[1u * 2u + 0u] == 0);
	assert(dst[1u * 2u + 1u] == 8191);

	int16_t quad[2u * 4u];
	memset(quad, 0x33, sizeof(quad));
	const float stereo[2u * 2u] = { 1.0f, -1.0f, 0.5f, 0.0f };
	assert(garnet_hda_write_pcm(quad, 2u, 0u, stereo, 2u, 2u, 4u) == 2u);
	assert(quad[0u] == INT16_MAX);
	assert(quad[1u] == INT16_MIN);
	assert(quad[2u] == 0);
	assert(quad[3u] == 0);
	assert(quad[4u] == 16383);
	assert(quad[5u] == 0);
	assert(quad[6u] == 0);
	assert(quad[7u] == 0);

	assert(garnet_hda_write_pcm(dst, 8u, 0u, NULL, 1u, 2u, 2u) == 0u);
	assert(garnet_hda_write_pcm(dst, 0u, 0u, src, 1u, 2u, 2u) == 0u);
	assert(garnet_hda_write_pcm(dst, 8u, 0u, src, 1u, 2u, 0u) == 0u);
}

static void test_zero_pcm_and_buffer_frames(void) {
	assert(garnet_hda_buffer_frames_for_channels(2u) == 49152u);
	assert(garnet_hda_buffer_frames_for_channels(3u) == 49152u);
	assert(garnet_hda_buffer_frames_for_channels(4u) == 24576u);
	assert(garnet_hda_buffer_frames_for_channels(5u) == 24576u);
	assert(garnet_hda_buffer_frames_for_channels(6u) == 16384u);
	assert(garnet_hda_buffer_frames_for_channels(7u) == 16384u);
	assert(garnet_hda_buffer_frames_for_channels(8u) == 12288u);
	assert(garnet_hda_buffer_frames_for_channels(10u) == 12288u);
	assert(garnet_hda_buffer_frames_for_channels(8u) > 10923u);

	int16_t ring[4u * 2u];
	for (size_t i = 0u; i < 8u; ++i) {
		ring[i] = 1234;
	}
	assert(garnet_hda_zero_pcm(ring, 4u, 3u, 2u, 2u) == 2u);
	assert(ring[0] == 0 && ring[1] == 0);
	assert(ring[2] == 1234 && ring[3] == 1234);
	assert(ring[4] == 1234 && ring[5] == 1234);
	assert(ring[6] == 0 && ring[7] == 0);
}

static void test_pcm_gain_ramp(void) {
	float src[8u * 2u];
	for (size_t i = 0u; i < 16u; ++i) {
		src[i] = 1.0f;
	}
	int16_t dst[8u * 2u];
	float gain = 1.0f;
	assert(garnet_hda_write_pcm_gain(dst, 8u, 0u, src, 8u, 2u, 2u, &gain, 0.0f, 0.25f) == 8u);
	assert(dst[0] == 24575 && dst[1] == 24575);
	assert(dst[2] == 16383 && dst[4] == 8191 && dst[6] == 0);
	assert(dst[14] == 0 && dst[15] == 0 && gain == 0.0f);

	/* Muted stays exactly silent whatever the source holds. */
	src[0] = NAN;
	src[1] = -INFINITY;
	assert(garnet_hda_write_pcm_gain(dst, 8u, 0u, src, 8u, 2u, 2u, &gain, 0.0f, 0.25f) == 8u);
	for (size_t i = 0u; i < 16u; ++i) {
		assert(dst[i] == 0);
	}

	src[0] = 1.0f;
	src[1] = 1.0f;
	assert(garnet_hda_write_pcm_gain(dst, 8u, 0u, src, 8u, 2u, 2u, &gain, 0.5f, 0.3f) == 8u);
	assert(dst[0] == 9830 && dst[2] == 16383 && dst[14] == 16383 && gain == 0.5f);
	assert(garnet_hda_volume_ramp_step(48000u) == 1.0f / 240.0f);
}

/* The layout must name the slots the kernel declares in the audio InfoFrame (CTA-861 CA). */
static void test_channel_labels_follow_hdmi_order(void) {
	/* CA 0x0b: FL FR LFE FC RL RR. */
	static const uint32_t surround51[] = { 1u, 2u, 4u, 3u, 5u, 6u };
	for (uint32_t i = 0u; i < 6u; ++i) {
		assert(garnet_hda_channel_label(i) == surround51[i]);
	}
	/* CA 0x13 adds the rear pair in slots 7 and 8. */
	assert(garnet_hda_channel_label(6u) == 33u);
	assert(garnet_hda_channel_label(7u) == 34u);
	assert(garnet_hda_channel_label(8u) == 0xffffffffu);
}

static void test_control_seqlock(void) {
	struct garnet_hda_control control;
	memset(&control, 0, sizeof(control));
	control.magic = GARNET_HDA_UC_MAGIC;
	control.version = GARNET_HDA_UC_VERSION;
	control.generation = 7u;
	control.stream_state = 1u;
	control.lpib_bytes = 8192u;
	control.play_frame = 2048u;
	control.stream_status = 0u;
	control.errors = 3u;
	control.play_sample_time = 123456789ull;
	control.play_host_time = 987654321ull;
	control.frames_played = 123456789ull;
	control.total_wraps = 3008ull;
	control.zero_sample_time = 49152ull * 3008ull;
	control.zero_host_time = 980000000ull;
	__atomic_store_n(&control.seq, 2u, __ATOMIC_RELEASE);

	struct garnet_hda_control_snapshot snapshot;
	assert(garnet_hda_control_read(&control, &snapshot));
	assert(snapshot.generation == 7u);
	assert(snapshot.stream_state == 1u);
	assert(snapshot.lpib_bytes == 8192u);
	assert(snapshot.play_frame == 2048u);
	assert(snapshot.errors == 3u);
	assert(snapshot.play_sample_time == 123456789ull);
	assert(snapshot.play_host_time == 987654321ull);
	assert(snapshot.frames_played == 123456789ull);
	assert(snapshot.total_wraps == 3008ull);
	assert(snapshot.zero_sample_time == 49152ull * 3008ull);
	assert(snapshot.zero_host_time == 980000000ull);

	__atomic_store_n(&control.seq, 3u, __ATOMIC_RELEASE);
	assert(!garnet_hda_control_read(&control, &snapshot));
	__atomic_store_n(&control.seq, 4u, __ATOMIC_RELEASE);
	assert(garnet_hda_control_read(&control, &snapshot));
	assert(!garnet_hda_control_read(NULL, &snapshot));
	assert(!garnet_hda_control_read(&control, NULL));
}

int main(void) {
	test_float_conversion();
	test_ring_offset();
	test_pcm_write_wrap_and_channels();
	test_zero_pcm_and_buffer_frames();
	test_pcm_gain_ramp();
	test_channel_labels_follow_hdmi_order();
	test_control_seqlock();
	return 0;
}
