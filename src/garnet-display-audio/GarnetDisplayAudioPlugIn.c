// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors

#include "garnet_display_audio_core.h"
#include "garnet_display_audio_eld_pure.h"
#include "garnet_display_audio_hda_pure.h"

#ifdef __APPLE__

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/graphics/IOGraphicsLib.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <IOKit/i2c/IOI2CInterface.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/lock.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
	GARNET_SAFETY_OFFSET_FRAMES = 64u,
	GARNET_CONFIG_CHANGE_SAMPLE_RATE = 1u,
	GARNET_CONFIG_CHANGE_FORMAT = 2u,
};

enum ddc_disabled_cache_state {
	GARNET_DDC_DISABLED_UNCACHED = 0u,
	GARNET_DDC_DISABLED_FALSE = 1u,
	GARNET_DDC_DISABLED_TRUE = 2u,
};

struct garnet_rt_slot {
	_Atomic uint32_t io_running;
	_Atomic uint32_t rt_in_flight;
	_Atomic uint32_t hda_active;
	_Atomic uint32_t sample_rate_hz;
	_Atomic uint32_t channels;
	_Atomic uint32_t buffer_frames;
	_Atomic uint32_t hda_channels;
	_Atomic uint32_t write_initialized;
	_Atomic uint64_t next_write_sample;
	_Atomic uint64_t anchor_host_time;
	_Atomic uint64_t timestamp_seed;
	_Atomic uint32_t gain_bits; /* float: software volume target */
	float ramp_gain;            /* IO thread only, or while quiesced */
};

struct garnet_hda_connection {
	_Atomic uint32_t ready;
	_Atomic uint32_t in_flight;
	_Atomic int32_t active_slot;
	io_connect_t connect;
	struct garnet_hda_info info;
	volatile struct garnet_hda_control *control;
	int16_t *pcm;
	mach_vm_size_t pcm_bytes;
	mach_vm_size_t control_bytes;
};

static void quiesce_rt_slot(struct garnet_rt_slot *rt) {
	atomic_store_explicit(&rt->io_running, 0u, memory_order_seq_cst);
	while (atomic_load_explicit(&rt->rt_in_flight, memory_order_seq_cst) != 0u) {
		sched_yield();
	}
}

static float rt_target_gain(struct garnet_rt_slot *rt) {
	const uint32_t bits = atomic_load_explicit(&rt->gain_bits, memory_order_relaxed);
	float gain;
	memcpy(&gain, &bits, sizeof(gain));
	return gain;
}

_Static_assert(kAudioChannelLabel_Left == 1 && kAudioChannelLabel_Right == 2 &&
                   kAudioChannelLabel_Center == 3 && kAudioChannelLabel_LFEScreen == 4 &&
                   kAudioChannelLabel_LeftSurround == 5 &&
                   kAudioChannelLabel_RightSurround == 6 &&
                   kAudioChannelLabel_RearSurroundLeft == 33 &&
                   kAudioChannelLabel_RearSurroundRight == 34,
               "channel label values in garnet_display_audio_hda_pure.h");

/* Stereo uses the tag alone; more channels describe every slot. */
static UInt32 channel_layout_size(uint32_t channels) {
	const uint32_t described = (channels == 2u) ? 0u : channels;
	return (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
	                described * sizeof(AudioChannelDescription));
}

static AudioServerPlugInHostRef g_host = NULL;
static _Atomic uint32_t g_ref_count = 0u;
/* Lock order: g_hda_lock -> g_state_lock. Never perform HDA IOKit IPC under g_state_lock. */
static pthread_mutex_t g_hda_lock = PTHREAD_MUTEX_INITIALIZER;
static os_unfair_lock g_state_lock = OS_UNFAIR_LOCK_INIT;
static struct garnet_audio_core g_core;
static struct garnet_rt_slot g_rt_slots[GARNET_AUDIO_MAX_DISPLAYS];
static uint32_t g_io_client_counts[GARNET_AUDIO_MAX_DISPLAYS];
static struct garnet_hda_connection g_hda = {
	.ready = 0u,
	.in_flight = 0u,
	.active_slot = -1,
};

struct garnet_fb_watch {
	uint64_t reg_id;
	io_object_t notification;
};

static dispatch_queue_t g_ddc_queue = NULL;
static dispatch_queue_t g_notify_queue = NULL;
static dispatch_source_t g_ddc_timer = NULL;
static dispatch_source_t g_refresh_timer = NULL;
static struct garnet_audio_modeset_recheck g_modeset_recheck;
static struct garnet_fb_watch g_fb_watches[GARNET_AUDIO_MAX_DISPLAYS];
static size_t g_fb_watch_count = 0u;
static IONotificationPortRef g_notify_port = NULL;
static io_iterator_t g_matched_iter = IO_OBJECT_NULL;
static io_iterator_t g_terminated_iter = IO_OBJECT_NULL;
static io_iterator_t g_hda_matched_iter = IO_OBJECT_NULL;
static io_iterator_t g_hda_terminated_iter = IO_OBJECT_NULL;
static io_iterator_t g_fb_matched_iter = IO_OBJECT_NULL;
static io_iterator_t g_fb_terminated_iter = IO_OBJECT_NULL;
static mach_timebase_info_data_t g_timebase = { 1u, 1u };

static _Atomic uint32_t g_ddc_disabled_cache = GARNET_DDC_DISABLED_UNCACHED;

static void schedule_refresh_on_ddc_queue(uint32_t delay_ms);
static void ensure_fb_interest_watch(io_service_t fb);
static bool query_garnet_ddc_disabled(void);

static uint64_t monotonic_now_ms(void) {
	const uint64_t ticks = mach_absolute_time();
	const uint64_t ns = (ticks / g_timebase.denom) * g_timebase.numer +
	                    ((ticks % g_timebase.denom) * g_timebase.numer) / g_timebase.denom;
	return ns / 1000000ull;
}

static bool garnet_hda_connect(void) {
	if (atomic_load_explicit(&g_hda.ready, memory_order_acquire) != 0u) {
		return true;
	}
	if (g_hda.connect != IO_OBJECT_NULL) {
		return false;
	}
	io_service_t service =
	    IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetHDAU"));
	if (service == IO_OBJECT_NULL) {
		return false;
	}
	io_connect_t connect = IO_OBJECT_NULL;
	const kern_return_t opened = IOServiceOpen(service, mach_task_self(), 0u, &connect);
	IOObjectRelease(service);
	if (opened != KERN_SUCCESS || connect == IO_OBJECT_NULL) {
		return false;
	}

	struct garnet_hda_info info;
	size_t info_size = sizeof(info);
	memset(&info, 0, sizeof(info));
	kern_return_t kr = IOConnectCallStructMethod(connect, kGarnetHDASelGetInfo, NULL, 0u,
	                                             &info, &info_size);
	if (kr != KERN_SUCCESS || info_size < sizeof(info) ||
	    info.magic != GARNET_HDA_UC_MAGIC || info.version != GARNET_HDA_UC_VERSION ||
	    info.channels < 1u || info.channels > GARNET_AUDIO_MAX_CHANNELS ||
	    info.bytes_per_frame != info.channels * 2u || info.buffer_frames == 0u ||
	    info.buffer_bytes == 0u || info.buffer_bytes > (1u << 20) ||
	    info.buffer_bytes != info.buffer_frames * info.bytes_per_frame) {
		IOServiceClose(connect);
		return false;
	}

	mach_vm_address_t pcm_addr = 0u;
	mach_vm_size_t pcm_size = 0u;
	mach_vm_address_t ctrl_addr = 0u;
	mach_vm_size_t ctrl_size = 0u;
	kr = IOConnectMapMemory64(connect, kGarnetHDAUMemoryPcm, mach_task_self(), &pcm_addr,
	                          &pcm_size, kIOMapAnywhere);
	if (kr != KERN_SUCCESS || pcm_addr == 0u || pcm_size < info.buffer_bytes) {
		if (kr == KERN_SUCCESS) {
			IOConnectUnmapMemory64(connect, kGarnetHDAUMemoryPcm, mach_task_self(), pcm_addr);
		}
		IOServiceClose(connect);
		return false;
	}
	kr = IOConnectMapMemory64(connect, kGarnetHDAUMemoryControl, mach_task_self(), &ctrl_addr,
	                          &ctrl_size, kIOMapAnywhere | kIOMapReadOnly);
	if (kr != KERN_SUCCESS || ctrl_addr == 0u ||
	    ctrl_size < sizeof(struct garnet_hda_control)) {
		if (kr == KERN_SUCCESS) {
			IOConnectUnmapMemory64(connect, kGarnetHDAUMemoryControl, mach_task_self(),
			                       ctrl_addr);
		}
		IOConnectUnmapMemory64(connect, kGarnetHDAUMemoryPcm, mach_task_self(), pcm_addr);
		IOServiceClose(connect);
		return false;
	}

	g_hda.connect = connect;
	g_hda.info = info;
	g_hda.pcm = (int16_t *)(uintptr_t)pcm_addr;
	g_hda.pcm_bytes = pcm_size;
	g_hda.control = (volatile struct garnet_hda_control *)(uintptr_t)ctrl_addr;
	g_hda.control_bytes = ctrl_size;
	atomic_store_explicit(&g_hda.active_slot, -1, memory_order_release);
	atomic_store_explicit(&g_hda.ready, 1u, memory_order_release);
	return true;
}

static void garnet_hda_disconnect(void) {
	atomic_store_explicit(&g_hda.ready, 0u, memory_order_release);
	atomic_store_explicit(&g_hda.active_slot, -1, memory_order_release);
	for (uint32_t slot = 0u; slot < GARNET_AUDIO_MAX_DISPLAYS; ++slot) {
		atomic_store_explicit(&g_rt_slots[slot].hda_active, 0u, memory_order_release);
	}
	while (atomic_load_explicit(&g_hda.in_flight, memory_order_acquire) != 0u) {
		sched_yield();
	}
	if (g_hda.connect != IO_OBJECT_NULL) {
		if (g_hda.control != NULL) {
			IOConnectUnmapMemory64(g_hda.connect, kGarnetHDAUMemoryControl, mach_task_self(),
			                       (mach_vm_address_t)(uintptr_t)g_hda.control);
		}
		if (g_hda.pcm != NULL) {
			IOConnectUnmapMemory64(g_hda.connect, kGarnetHDAUMemoryPcm, mach_task_self(),
			                       (mach_vm_address_t)(uintptr_t)g_hda.pcm);
		}
		IOServiceClose(g_hda.connect);
	}
	g_hda.connect = IO_OBJECT_NULL;
	g_hda.control = NULL;
	g_hda.pcm = NULL;
	g_hda.pcm_bytes = 0u;
	g_hda.control_bytes = 0u;
	memset(&g_hda.info, 0, sizeof(g_hda.info));
	atomic_store_explicit(&g_hda.active_slot, -1, memory_order_release);
}

static bool garnet_hda_start_slot(uint32_t slot,
                                  const struct garnet_audio_device_state *dev) {
	if (slot >= GARNET_AUDIO_MAX_DISPLAYS || dev == NULL ||
	    atomic_load_explicit(&g_hda.ready, memory_order_acquire) == 0u) {
		return false;
	}
	int32_t expected = -1;
	if (!atomic_compare_exchange_strong_explicit(&g_hda.active_slot, &expected,
	                                             (int32_t)slot, memory_order_acq_rel,
	                                             memory_order_acquire) &&
	    expected != (int32_t)slot) {
		return false;
	}
	struct garnet_hda_start request;
	memset(&request, 0, sizeof(request));
	request.magic = GARNET_HDA_UC_MAGIC;
	request.version = GARNET_HDA_UC_VERSION;
	request.sample_rate_hz =
	    dev->nominal_sample_rate ? dev->nominal_sample_rate : GARNET_AUDIO_DEFAULT_RATE_HZ;
	request.channels = dev->max_channels;
	if ((request.channels & 1u) != 0u) {
		request.channels &= ~1u;
	}
	if (request.channels < GARNET_AUDIO_MIN_CHANNELS) {
		request.channels = GARNET_AUDIO_MIN_CHANNELS;
	}
	if (request.channels > GARNET_AUDIO_MAX_CHANNELS) {
		request.channels = GARNET_AUDIO_MAX_CHANNELS;
	}
	request.bits_per_sample = 16u;
	request.endpoint_hint = dev->hda_endpoint_id;

	struct garnet_hda_info info;
	size_t info_size = sizeof(info);
	memset(&info, 0, sizeof(info));
	const kern_return_t kr =
	    IOConnectCallStructMethod(g_hda.connect, kGarnetHDASelStart, &request,
	                              sizeof(request), &info, &info_size);
	if (kr != KERN_SUCCESS || info_size < sizeof(info) ||
	    info.magic != GARNET_HDA_UC_MAGIC ||
	    info.sample_rate_hz != request.sample_rate_hz ||
	    info.channels != request.channels || info.bytes_per_frame != info.channels * 2u ||
	    info.buffer_frames == 0u || info.buffer_bytes != info.buffer_frames * info.bytes_per_frame ||
	    info.buffer_bytes > g_hda.pcm_bytes) {
		atomic_store_explicit(&g_hda.active_slot, -1, memory_order_release);
		return false;
	}
	atomic_store_explicit(&g_rt_slots[slot].buffer_frames, info.buffer_frames, memory_order_release);
	atomic_store_explicit(&g_rt_slots[slot].hda_channels, info.channels, memory_order_release);
	atomic_store_explicit(&g_rt_slots[slot].write_initialized, 0u, memory_order_release);
	atomic_store_explicit(&g_rt_slots[slot].next_write_sample, 0u, memory_order_release);
	atomic_store_explicit(&g_rt_slots[slot].hda_active, 1u, memory_order_release);
	return true;
}

static void garnet_hda_stop_slot(uint32_t slot) {
	if (slot >= GARNET_AUDIO_MAX_DISPLAYS) {
		return;
	}
	int32_t expected = (int32_t)slot;
	if (atomic_compare_exchange_strong_explicit(&g_hda.active_slot, &expected, -1,
	                                            memory_order_acq_rel,
	                                            memory_order_acquire)) {
		if (atomic_load_explicit(&g_hda.ready, memory_order_acquire) != 0u &&
		    g_hda.connect != IO_OBJECT_NULL) {
			(void)IOConnectCallScalarMethod(g_hda.connect, kGarnetHDASelStop, NULL, 0u,
			                                NULL, NULL);
		}
	}
	atomic_store_explicit(&g_rt_slots[slot].hda_active, 0u, memory_order_release);
}

static double host_ticks_per_second(void) {
	return (1e9 * (double)g_timebase.denom) / (double)g_timebase.numer;
}

static void notify_property_async(AudioObjectID obj_id, AudioObjectPropertySelector selector,
                                  AudioObjectPropertyScope scope) {
	if (g_host == NULL || g_notify_queue == NULL) {
		return;
	}
	dispatch_async(g_notify_queue, ^{
		AudioObjectPropertyAddress addr = {
			.mSelector = selector,
			.mScope = scope,
			.mElement = kAudioObjectPropertyElementMain,
		};
		g_host->PropertiesChanged(g_host, obj_id, 1u, &addr);
	});
}

static void arm_ddc_timer_locked(uint64_t now_ms) {
	if (g_ddc_timer == NULL) {
		return;
	}
	bool has_pending = false;
	const uint64_t due_ms = garnet_audio_next_due_ms(&g_core, now_ms, &has_pending);
	if (!has_pending) {
		dispatch_source_set_timer(g_ddc_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0u);
		return;
	}
	uint64_t delay_ms = (due_ms > now_ms) ? (due_ms - now_ms) : 0u;
	if (delay_ms > (uint64_t)GARNET_AUDIO_NAK_BACKOFF_MAX_MS) {
		delay_ms = (uint64_t)GARNET_AUDIO_NAK_BACKOFF_MAX_MS;
	}
	const dispatch_time_t when =
	    dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delay_ms * NSEC_PER_MSEC));
	dispatch_source_set_timer(g_ddc_timer, when, DISPATCH_TIME_FOREVER, 2ull * NSEC_PER_MSEC);
}

static void load_policy_from_system(struct garnet_audio_policy *policy) {
	garnet_audio_policy_default(policy);
	policy->ddc_disabled = query_garnet_ddc_disabled();

	const char *env_val = getenv("GARNET_DISPLAY_AUDIO");
	if (garnet_audio_parse_env_opt_out(env_val)) {
		policy->opt_out = true;
	}

	CFPropertyListRef pref =
	    CFPreferencesCopyAppValue(CFSTR("Disabled"), CFSTR("org.garnet.display-audio"));
	if (pref != NULL) {
		if (CFGetTypeID(pref) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)pref)) {
			policy->opt_out = true;
		}
		CFRelease(pref);
	}
}

static bool cf_dict_get_u32(CFDictionaryRef dict, CFStringRef key, uint32_t *out_val) {
	if (dict == NULL || key == NULL) {
		return false;
	}
	CFTypeRef ref = CFDictionaryGetValue(dict, key);
	if (ref == NULL || CFGetTypeID(ref) != CFNumberGetTypeID()) {
		return false;
	}
	SInt64 tmp = 0;
	if (!CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt64Type, &tmp) || tmp < 0 ||
	    tmp > (SInt64)UINT32_MAX) {
		return false;
	}
	*out_val = (uint32_t)tmp;
	return true;
}

static uint32_t parse_audio_rates_string(const char *rates_str) {
	if (rates_str == NULL || rates_str[0] == '\0') {
		return 0u;
	}
	uint32_t mask = 0u;
	if (strstr(rates_str, "32000") != NULL || strstr(rates_str, "32k") != NULL) {
		mask |= GARNET_AUDIO_RATE_32000;
	}
	if (strstr(rates_str, "44100") != NULL || strstr(rates_str, "44.1k") != NULL) {
		mask |= GARNET_AUDIO_RATE_44100;
	}
	if (strstr(rates_str, "48000") != NULL || strstr(rates_str, "48k") != NULL) {
		mask |= GARNET_AUDIO_RATE_48000;
	}
	if (strstr(rates_str, "88200") != NULL || strstr(rates_str, "88.2k") != NULL) {
		mask |= GARNET_AUDIO_RATE_88200;
	}
	if (strstr(rates_str, "96000") != NULL || strstr(rates_str, "96k") != NULL) {
		mask |= GARNET_AUDIO_RATE_96000;
	}
	if (strstr(rates_str, "176400") != NULL || strstr(rates_str, "176.4k") != NULL) {
		mask |= GARNET_AUDIO_RATE_176400;
	}
	if (strstr(rates_str, "192000") != NULL || strstr(rates_str, "192k") != NULL) {
		mask |= GARNET_AUDIO_RATE_192000;
	}
	return mask;
}

static io_registry_entry_t find_ancestor_framebuffer(io_service_t display_service) {
	io_registry_entry_t cur = display_service;
	IOObjectRetain(cur);
	for (uint32_t depth = 0u; depth < 6u; ++depth) {
		io_registry_entry_t parent = IO_OBJECT_NULL;
		if (IORegistryEntryGetParentEntry(cur, kIOServicePlane, &parent) != KERN_SUCCESS ||
		    parent == IO_OBJECT_NULL) {
			IOObjectRelease(cur);
			return IO_OBJECT_NULL;
		}
		IOObjectRelease(cur);
		if (IOObjectConformsTo(parent, "IOFramebuffer")) {
			return parent;
		}
		cur = parent;
	}
	IOObjectRelease(cur);
	return IO_OBJECT_NULL;
}

static enum garnet_audio_fb_state
populate_framebuffer_metadata(io_service_t display_service,
                              struct garnet_audio_display_desc *desc) {
	io_registry_entry_t fb = find_ancestor_framebuffer(display_service);
	if (fb == IO_OBJECT_NULL) {
		return GARNET_AUDIO_FB_STATE_INACTIVE;
	}
	ensure_fb_interest_watch(fb);

	CFTypeRef ep_ref = IORegistryEntryCreateCFProperty(fb, CFSTR("Garnet,AudioEndpoint"),
	                                                   kCFAllocatorDefault, kNilOptions);
	if (ep_ref != NULL) {
		if (CFGetTypeID(ep_ref) == CFNumberGetTypeID()) {
			SInt64 v = 0;
			if (CFNumberGetValue((CFNumberRef)ep_ref, kCFNumberSInt64Type, &v) && v >= 0) {
				desc->hda_endpoint_id = (uint32_t)v;
			}
		}
		CFRelease(ep_ref);
	}

	CFTypeRef ch_ref = IORegistryEntryCreateCFProperty(fb, CFSTR("Garnet,AudioChannelsMax"),
	                                                   kCFAllocatorDefault, kNilOptions);
	if (ch_ref != NULL) {
		if (CFGetTypeID(ch_ref) == CFNumberGetTypeID()) {
			SInt64 v = 0;
			if (CFNumberGetValue((CFNumberRef)ch_ref, kCFNumberSInt64Type, &v) && v >= 2) {
				desc->max_channels = garnet_hda_even_channels((uint32_t)v);
			}
		}
		CFRelease(ch_ref);
	}

	CFTypeRef rates_ref = IORegistryEntryCreateCFProperty(fb, CFSTR("Garnet,AudioRatesHz"),
	                                                      kCFAllocatorDefault, kNilOptions);
	if (rates_ref != NULL) {
		if (CFGetTypeID(rates_ref) == CFStringGetTypeID()) {
			char buf[128];
			if (CFStringGetCString((CFStringRef)rates_ref, buf, (CFIndex)sizeof(buf),
			                       kCFStringEncodingUTF8)) {
				desc->sample_rate_mask = parse_audio_rates_string(buf);
			}
		}
		CFRelease(rates_ref);
	}

	CFTypeRef state_ref = IORegistryEntryCreateCFProperty(fb, CFSTR("Garnet,AudioState"),
	                                                      kCFAllocatorDefault, kNilOptions);
	enum garnet_audio_fb_state fb_state = GARNET_AUDIO_FB_STATE_INACTIVE;
	if (state_ref != NULL) {
		if (CFGetTypeID(state_ref) == CFStringGetTypeID()) {
			char buf[128];
			if (CFStringGetCString((CFStringRef)state_ref, buf, (CFIndex)sizeof(buf),
			                       kCFStringEncodingUTF8)) {
				if (strstr(buf, "(DP ") != NULL) {
					desc->transport = GARNET_AUDIO_TRANSPORT_DISPLAYPORT;
				} else if (strstr(buf, "(HDMI ") != NULL) {
					desc->transport = GARNET_AUDIO_TRANSPORT_HDMI;
				}
				fb_state = garnet_audio_classify_fb_state(buf);
			}
		}
		CFRelease(state_ref);
	}
	if (fb_state != GARNET_AUDIO_FB_STATE_READY) {
		desc->max_channels = 0u;
	}

	if (garnet_audio_name_needs_eld_fallback(desc->name)) {
		CFTypeRef eld_ref = IORegistryEntryCreateCFProperty(fb, CFSTR("Garnet,AudioEld"),
		                                                    kCFAllocatorDefault, kNilOptions);
		if (eld_ref != NULL) {
			if (CFGetTypeID(eld_ref) == CFDataGetTypeID()) {
				const CFIndex eld_len = CFDataGetLength((CFDataRef)eld_ref);
				const UInt8 *eld_bytes = CFDataGetBytePtr((CFDataRef)eld_ref);
				if (eld_bytes != NULL && eld_len > 0) {
					(void)garnet_audio_apply_eld_name_fallback(desc->name, sizeof(desc->name),
					                                           eld_bytes, (size_t)eld_len);
				}
			}
			CFRelease(eld_ref);
		}
	}

	IOObjectRelease(fb);
	return fb_state;
}

struct display_name_ctx {
	char *dst;
	size_t size;
	bool found;
};

static void extract_first_name_applier(const void *key, const void *val, void *context) {
	(void)key;
	struct display_name_ctx *ctx = (struct display_name_ctx *)context;
	if (ctx->found || val == NULL || CFGetTypeID(val) != CFStringGetTypeID()) {
		return;
	}
	if (CFStringGetCString((CFStringRef)val, ctx->dst, (CFIndex)ctx->size,
	                       kCFStringEncodingUTF8) &&
	    ctx->dst[0] != '\0') {
		ctx->found = true;
	}
}

static void extract_display_name(io_service_t display_service, char *out_name, size_t out_size) {
	out_name[0] = '\0';
	CFDictionaryRef info =
	    IODisplayCreateInfoDictionary(display_service, kIODisplayOnlyPreferredName);
	if (info == NULL) {
		return;
	}
	CFDictionaryRef names = CFDictionaryGetValue(info, CFSTR(kDisplayProductName));
	if (names != NULL && CFGetTypeID(names) == CFDictionaryGetTypeID()) {
		struct display_name_ctx ctx = { .dst = out_name, .size = out_size, .found = false };
		CFDictionaryApplyFunction(names, extract_first_name_applier, &ctx);
	}
	CFRelease(info);
}

static bool cf_data_read_le32(CFTypeRef ref, uint32_t *out_val) {
	if (ref == NULL || CFGetTypeID(ref) != CFDataGetTypeID()) {
		return false;
	}
	const CFIndex len = CFDataGetLength((CFDataRef)ref);
	if (len < 2) {
		return false;
	}
	uint8_t bytes[4] = { 0u, 0u, 0u, 0u };
	const CFIndex n = (len >= 4) ? 4 : len;
	CFDataGetBytes((CFDataRef)ref, CFRangeMake(0, n), bytes);
	*out_val = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) |
	           ((uint32_t)bytes[3] << 24);
	return true;
}

static bool is_garnet_framebuffer_service(io_registry_entry_t fb) {
	if (fb == IO_OBJECT_NULL) {
		return false;
	}

	io_name_t cls_name;
	memset(cls_name, 0, sizeof(cls_name));
	if (IOObjectGetClass(fb, cls_name) == KERN_SUCCESS &&
	    garnet_audio_is_garnet_framebuffer_class(cls_name)) {
		return true;
	}

	/* Fallback: accept framebuffers whose ancestor IOPCIDevice is an AMD RDNA4 GPU (0x1002). */
	bool matched = false;
	io_registry_entry_t cur = fb;
	IOObjectRetain(cur);
	for (uint32_t depth = 0u; depth < 6u; ++depth) {
		io_registry_entry_t parent = IO_OBJECT_NULL;
		if (IORegistryEntryGetParentEntry(cur, kIOServicePlane, &parent) != KERN_SUCCESS ||
		    parent == IO_OBJECT_NULL) {
			break;
		}
		IOObjectRelease(cur);
		cur = parent;
		if (IOObjectConformsTo(cur, "IOPCIDevice")) {
			CFTypeRef vref = IORegistryEntryCreateCFProperty(cur, CFSTR("vendor-id"),
			                                                 kCFAllocatorDefault, kNilOptions);
			CFTypeRef dref = IORegistryEntryCreateCFProperty(cur, CFSTR("device-id"),
			                                                 kCFAllocatorDefault, kNilOptions);
			uint32_t vid = 0u, did = 0u;
			if (cf_data_read_le32(vref, &vid) && cf_data_read_le32(dref, &did) &&
			    garnet_audio_is_rdna4_pci_ids(vid, did)) {
				matched = true;
			}
			if (vref != NULL) {
				CFRelease(vref);
			}
			if (dref != NULL) {
				CFRelease(dref);
			}
			break;
		}
	}
	IOObjectRelease(cur);
	return matched;
}

static bool query_garnet_ddc_disabled(void) {
	const uint32_t cached =
	    atomic_load_explicit(&g_ddc_disabled_cache, memory_order_acquire);
	if (cached == GARNET_DDC_DISABLED_FALSE) {
		return false;
	}
	if (cached == GARNET_DDC_DISABLED_TRUE) {
		return true;
	}

	bool observed = false;
	bool disabled = false;
	CFMutableDictionaryRef match = IOServiceMatching("IOFramebuffer");
	if (match == NULL) {
		return false;
	}
	io_iterator_t iter = IO_OBJECT_NULL;
	if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) {
		return false;
	}
	io_service_t fb = IO_OBJECT_NULL;
	while ((fb = IOIteratorNext(iter)) != IO_OBJECT_NULL) {
		if (is_garnet_framebuffer_service(fb)) {
			CFTypeRef ref = IORegistryEntryCreateCFProperty(
			    fb, CFSTR("Garnet,DdcDisabled"), kCFAllocatorDefault, kNilOptions);
			if (ref != NULL) {
				if (CFGetTypeID(ref) == CFNumberGetTypeID()) {
					SInt32 value = 0;
					if (CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt32Type, &value)) {
						observed = true;
						if (value != 0) {
							disabled = true;
						}
					}
				}
				CFRelease(ref);
			}
		}
		IOObjectRelease(fb);
		if (disabled) {
			break;
		}
	}
	IOObjectRelease(iter);

	if (observed) {
		atomic_store_explicit(&g_ddc_disabled_cache,
		                      disabled ? GARNET_DDC_DISABLED_TRUE : GARNET_DDC_DISABLED_FALSE,
		                      memory_order_release);
	}
	return disabled;
}

static bool is_garnet_display_service(io_service_t display_service) {
	io_registry_entry_t fb = find_ancestor_framebuffer(display_service);
	if (fb == IO_OBJECT_NULL) {
		return false;
	}
	const bool matched = is_garnet_framebuffer_service(fb);
	IOObjectRelease(fb);
	return matched;
}

static bool read_ddcci_vcp_via_i2c(io_service_t display_service, uint8_t vcp_code,
                                   uint16_t *out_cur, uint16_t *out_max);

static size_t discover_eligible_displays(struct garnet_audio_display_desc *out_descs,
                                         size_t max_descs, bool allow_ddc_probe,
                                         bool *out_saw_transient_modeset) {
	if (out_saw_transient_modeset != NULL) {
		*out_saw_transient_modeset = false;
	}
	size_t found = 0u;
	io_iterator_t iter = IO_OBJECT_NULL;
	CFMutableDictionaryRef match = IOServiceMatching("AppleDisplay");
	if (match == NULL) {
		return 0u;
	}
	if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) {
		return 0u;
	}

	io_service_t svc = IO_OBJECT_NULL;
	while ((svc = IOIteratorNext(iter)) != IO_OBJECT_NULL && found < max_descs) {
		uint64_t reg_id = 0u;
		if (IORegistryEntryGetRegistryEntryID(svc, &reg_id) != KERN_SUCCESS || reg_id == 0u) {
			IOObjectRelease(svc);
			continue;
		}

		if (!is_garnet_display_service(svc)) {
			IOObjectRelease(svc);
			continue;
		}

		CFDictionaryRef params = NULL;
		(void)IODisplayCopyParameters(svc, kNilOptions, &params);

		uint32_t vmin = 0u, vmax = 0u, vcur = 0u;
		bool has_vcp_vol = false;
		if (params != NULL) {
			CFDictionaryRef vol_dict =
			    (CFDictionaryRef)CFDictionaryGetValue(params, CFSTR("speaker-volume"));
			if (vol_dict != NULL && CFGetTypeID(vol_dict) == CFDictionaryGetTypeID() &&
			    cf_dict_get_u32(vol_dict, CFSTR("min"), &vmin) &&
			    cf_dict_get_u32(vol_dict, CFSTR("max"), &vmax) && vmax > vmin) {
				if (!cf_dict_get_u32(vol_dict, CFSTR("value"), &vcur)) {
					vcur = vmin;
				}
				has_vcp_vol = true;
			}
		}

		struct garnet_audio_display_desc *d = &out_descs[found];
		memset(d, 0, sizeof(*d));
		d->registry_id = reg_id;
		d->display_id = (uint32_t)(reg_id & 0xFFFFFFFFu);
		d->hda_endpoint_id = UINT32_MAX;
		d->nominal_sample_rate = GARNET_AUDIO_DEFAULT_RATE_HZ;
		d->max_channels = GARNET_AUDIO_MIN_CHANNELS;
		extract_display_name(svc, d->name, sizeof(d->name));
		const enum garnet_audio_fb_state fb_state = populate_framebuffer_metadata(svc, d);
		if (fb_state == GARNET_AUDIO_FB_STATE_TRANSIENT_MODESET &&
		    d->hda_endpoint_id != UINT32_MAX && out_saw_transient_modeset != NULL) {
			*out_saw_transient_modeset = true;
		}

		if (has_vcp_vol) {
			d->supports_speaker_volume = true;
			d->vcp_min = vmin;
			d->vcp_max = vmax;
			d->vcp_current = vcur;
			CFDictionaryRef mute_dict = (CFDictionaryRef)CFDictionaryGetValue(
			    params, CFSTR("audio-mute-and-screen-blank"));
			if (mute_dict != NULL && CFGetTypeID(mute_dict) == CFDictionaryGetTypeID()) {
				uint32_t mval = GARNET_AUDIO_VCP_MUTE_OFF;
				d->supports_mute_vcp = true;
				if (cf_dict_get_u32(mute_dict, CFSTR("value"), &mval)) {
					d->initial_muted = (mval == GARNET_AUDIO_VCP_MUTE_ON);
				}
			}
			if (d->max_channels >= GARNET_AUDIO_MIN_CHANNELS) {
				found++;
			}
		} else if (d->hda_endpoint_id != UINT32_MAX &&
		           d->max_channels >= GARNET_AUDIO_MIN_CHANNELS) {
			/* Full SIP BootKC omits IODisplayParameterHandler; expose active
			 * GarnetHDAU DP/HDMI endpoints and probe VCP 0x62 / 0x8D over IOI2CInterface. */
			d->supports_speaker_volume = true;
			d->vcp_min = 0u;
			d->vcp_max = 100u;
			d->vcp_current = 50u;
			d->supports_mute_vcp = false;
			d->initial_muted = false;
			d->software_volume = true;

			if (allow_ddc_probe) {
				uint16_t cur62 = 0u, max62 = 0u;
				if (read_ddcci_vcp_via_i2c(svc, GARNET_AUDIO_VCP_SPEAKER_VOLUME, &cur62, &max62)) {
					d->vcp_max = max62;
					d->vcp_current = cur62;
					d->software_volume = false;
				}
				uint16_t cur8d = 0u;
				if (read_ddcci_vcp_via_i2c(svc, GARNET_AUDIO_VCP_MUTE, &cur8d, NULL)) {
					const uint8_t low = (uint8_t)(cur8d & 0xFFu);
					if (low == GARNET_AUDIO_VCP_MUTE_ON || low == GARNET_AUDIO_VCP_MUTE_OFF) {
						d->supports_mute_vcp = true;
						d->initial_muted = (low == GARNET_AUDIO_VCP_MUTE_ON);
					}
				}
			}
			found++;
		}

		if (params != NULL) {
			CFRelease(params);
		}
		IOObjectRelease(svc);
	}

	IOObjectRelease(iter);
	return found;
}

static IOI2CConnectRef open_display_i2c_connect(io_service_t display_service) {
	io_registry_entry_t fb = find_ancestor_framebuffer(display_service);
	if (fb == IO_OBJECT_NULL) {
		return NULL;
	}

	IOItemCount bus_count = 0u;
	if (IOFBGetI2CInterfaceCount(fb, &bus_count) != KERN_SUCCESS || bus_count == 0u) {
		IOObjectRelease(fb);
		return NULL;
	}

	io_service_t i2c_svc = IO_OBJECT_NULL;
	if (IOFBCopyI2CInterfaceForBus(fb, 0u, &i2c_svc) != KERN_SUCCESS ||
	    i2c_svc == IO_OBJECT_NULL) {
		IOObjectRelease(fb);
		return NULL;
	}
	IOObjectRelease(fb);

	IOI2CConnectRef connect = NULL;
	if (IOI2CInterfaceOpen(i2c_svc, kNilOptions, &connect) != KERN_SUCCESS) {
		connect = NULL;
	}
	IOObjectRelease(i2c_svc);
	return connect;
}

static bool read_ddcci_vcp_via_i2c(io_service_t display_service, uint8_t vcp_code,
                                   uint16_t *out_cur, uint16_t *out_max) {
	IOI2CConnectRef connect = open_display_i2c_connect(display_service);
	if (connect == NULL) {
		return false;
	}

	uint8_t tx[5];
	uint8_t rx[16];
	memset(rx, 0, sizeof(rx));
	garnet_audio_ddcci_encode_get_vcp(vcp_code, tx);

	IOI2CRequest req;
	memset(&req, 0, sizeof(req));
	req.commFlags = 0u;
	req.sendAddress = 0x6Eu;
	req.sendTransactionType = kIOI2CSimpleTransactionType;
	req.sendBuffer = (vm_address_t)tx;
	req.sendBytes = (UInt32)sizeof(tx);
	req.replyAddress = 0x6Fu;
	req.replyTransactionType = kIOI2CDDCciReplyTransactionType;
	req.replyBuffer = (vm_address_t)rx;
	req.replyBytes = (UInt32)sizeof(rx);
	const uint64_t delay_ns = 40ull * NSEC_PER_MSEC;
	req.minReplyDelay = (g_timebase.numer != 0u)
	                        ? (delay_ns * (uint64_t)g_timebase.denom) / (uint64_t)g_timebase.numer
	                        : delay_ns;

	const kern_return_t kr = IOI2CSendRequest(connect, kNilOptions, &req);
	IOI2CInterfaceClose(connect, kNilOptions);
	if (kr != KERN_SUCCESS || req.result != KERN_SUCCESS) {
		return false;
	}
	const size_t reply_len =
	    (req.replyBytes <= sizeof(rx)) ? (size_t)req.replyBytes : sizeof(rx);
	return garnet_audio_ddcci_decode_vcp_reply(rx, reply_len, vcp_code, out_cur, out_max);
}

static bool send_ddcci_vcp_via_i2c(io_service_t display_service, uint8_t vcp_code, uint16_t value) {
	IOI2CConnectRef connect = open_display_i2c_connect(display_service);
	if (connect == NULL) {
		return false;
	}

	uint8_t payload[7];
	garnet_audio_ddcci_encode_set_vcp(vcp_code, value, payload);

	IOI2CRequest req;
	memset(&req, 0, sizeof(req));
	req.commFlags = 0u;
	req.sendAddress = 0x6Eu;
	req.sendTransactionType = kIOI2CSimpleTransactionType;
	req.sendBuffer = (vm_address_t)payload;
	req.sendBytes = (UInt32)sizeof(payload);
	req.replyTransactionType = kIOI2CNoTransactionType;

	const kern_return_t kr = IOI2CSendRequest(connect, kNilOptions, &req);
	IOI2CInterfaceClose(connect, kNilOptions);
	return (kr == KERN_SUCCESS && req.result == KERN_SUCCESS);
}

static bool write_vcp_param(io_service_t svc, CFStringRef param_key, uint8_t vcp_code,
                            uint32_t val) {
	const kern_return_t kr = IODisplaySetIntegerParameter(svc, kNilOptions, param_key, (SInt32)val);
	if (kr == KERN_SUCCESS) {
		return true;
	}
	return send_ddcci_vcp_via_i2c(svc, vcp_code, (uint16_t)(val & 0xFFFFu));
}

static bool execute_hw_cmd_off_lock(const struct garnet_audio_hw_cmd *cmd) {
	CFMutableDictionaryRef match = IORegistryEntryIDMatching(cmd->registry_id);
	if (match == NULL) {
		return false;
	}
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
	if (svc == IO_OBJECT_NULL) {
		return false;
	}

	bool ok = true;
	if (cmd->write_volume && cmd->write_mute &&
	    cmd->mute_vcp_value == GARNET_AUDIO_VCP_MUTE_OFF) {
		/* Lower/set volume before unmuting so monitors do not pop at the previous level. */
		ok = write_vcp_param(svc, CFSTR("speaker-volume"), GARNET_AUDIO_VCP_SPEAKER_VOLUME,
		                     cmd->volume_vcp_value);
		if (ok) {
			ok = write_vcp_param(svc, CFSTR("audio-mute-and-screen-blank"), GARNET_AUDIO_VCP_MUTE,
			                     cmd->mute_vcp_value);
		}
	} else {
		if (cmd->write_mute) {
			ok = write_vcp_param(svc, CFSTR("audio-mute-and-screen-blank"), GARNET_AUDIO_VCP_MUTE,
			                     cmd->mute_vcp_value);
		}
		if (ok && cmd->write_volume) {
			ok = write_vcp_param(svc, CFSTR("speaker-volume"), GARNET_AUDIO_VCP_SPEAKER_VOLUME,
			                     cmd->volume_vcp_value);
		}
	}

	IOObjectRelease(svc);
	return ok;
}

/* Caller holds g_state_lock. */
static void publish_gain_locked(uint32_t slot) {
	const float gain = garnet_audio_software_gain(&g_core, slot);
	uint32_t bits;
	memcpy(&bits, &gain, sizeof(bits));
	atomic_store_explicit(&g_rt_slots[slot].gain_bits, bits, memory_order_relaxed);
}

static void ddc_timer_fire(void *ctx) {
	(void)ctx;
	const uint64_t now_ms = monotonic_now_ms();

	struct garnet_audio_hw_cmd cmds[GARNET_AUDIO_MAX_DISPLAYS];
	size_t cmd_count = 0u;

	os_unfair_lock_lock(&g_state_lock);
	for (uint32_t slot = 0u; slot < GARNET_AUDIO_MAX_DISPLAYS; ++slot) {
		if (garnet_audio_poll_flush(&g_core, slot, now_ms, &cmds[cmd_count])) {
			cmd_count++;
		}
	}
	os_unfair_lock_unlock(&g_state_lock);

	for (size_t i = 0u; i < cmd_count; ++i) {
		const bool ok = execute_hw_cmd_off_lock(&cmds[i]);
		const uint64_t done_ms = monotonic_now_ms();
		os_unfair_lock_lock(&g_state_lock);
		garnet_audio_complete_flush(&g_core, cmds[i].slot, done_ms, ok);
		os_unfair_lock_unlock(&g_state_lock);
	}

	os_unfair_lock_lock(&g_state_lock);
	arm_ddc_timer_locked(monotonic_now_ms());
	os_unfair_lock_unlock(&g_state_lock);
}

static void refresh_displays_on_ddc_queue(bool notify) {
	struct garnet_audio_policy policy;
	load_policy_from_system(&policy);

	struct garnet_audio_display_desc descs[GARNET_AUDIO_MAX_DISPLAYS];
	size_t count = 0u;
	bool saw_transient_modeset = false;
	if (!policy.opt_out) {
		pthread_mutex_lock(&g_hda_lock);
		const bool hda_ok = garnet_hda_connect();
		pthread_mutex_unlock(&g_hda_lock);
		if (hda_ok) {
			count = discover_eligible_displays(descs, GARNET_AUDIO_MAX_DISPLAYS,
			                                   !policy.ddc_disabled, &saw_transient_modeset);
		}
	}

	pthread_mutex_lock(&g_hda_lock);
	os_unfair_lock_lock(&g_state_lock);
	const bool policy_hid = garnet_audio_core_set_policy(&g_core, &policy);
	const struct garnet_audio_reconcile_result res =
	    garnet_audio_reconcile_displays(&g_core, descs, count);

	struct garnet_audio_device_state snaps[GARNET_AUDIO_MAX_DISPLAYS];
	memcpy(snaps, g_core.devices, sizeof(snaps));
	for (uint32_t slot = 0u; slot < GARNET_AUDIO_MAX_DISPLAYS; ++slot) {
		publish_gain_locked(slot);
	}

	uint32_t changed_vol_ids[GARNET_AUDIO_MAX_DISPLAYS];
	uint32_t changed_mute_ids[GARNET_AUDIO_MAX_DISPLAYS];
	size_t changed_ctrl_count = 0u;
	for (uint32_t slot = 0u; slot < GARNET_AUDIO_MAX_DISPLAYS; ++slot) {
		if ((res.controls_changed_mask & (1u << slot)) != 0u && g_core.devices[slot].active) {
			changed_vol_ids[changed_ctrl_count] = g_core.devices[slot].volume_object_id;
			changed_mute_ids[changed_ctrl_count] = g_core.devices[slot].mute_object_id;
			changed_ctrl_count++;
		}
	}
	os_unfair_lock_unlock(&g_state_lock);

	uint32_t format_changed_dev_ids[GARNET_AUDIO_MAX_DISPLAYS];
	size_t format_changed_count = 0u;
	for (uint32_t slot = 0u; slot < GARNET_AUDIO_MAX_DISPLAYS; ++slot) {
		if ((res.added_mask & (1u << slot)) != 0u) {
			const struct garnet_audio_device_state *dev = &snaps[slot];
			quiesce_rt_slot(&g_rt_slots[slot]);
			atomic_store_explicit(&g_rt_slots[slot].sample_rate_hz, dev->nominal_sample_rate,
			                      memory_order_release);
			atomic_store_explicit(&g_rt_slots[slot].channels, dev->max_channels,
			                      memory_order_release);
			atomic_store_explicit(&g_rt_slots[slot].buffer_frames,
			                      garnet_hda_buffer_frames_for_channels(dev->max_channels),
			                      memory_order_release);
			atomic_store_explicit(&g_rt_slots[slot].hda_channels,
			                      garnet_hda_even_channels(dev->max_channels),
			                      memory_order_release);
			atomic_store_explicit(&g_rt_slots[slot].write_initialized, 0u,
			                      memory_order_release);
			atomic_fetch_add_explicit(&g_rt_slots[slot].timestamp_seed, 1u, memory_order_relaxed);
		} else if ((res.removed_mask & (1u << slot)) != 0u) {
			quiesce_rt_slot(&g_rt_slots[slot]);
			garnet_hda_stop_slot(slot);
			g_io_client_counts[slot] = 0u;
		} else if ((res.format_changed_mask & (1u << slot)) != 0u && snaps[slot].active) {
			format_changed_dev_ids[format_changed_count++] = snaps[slot].device_object_id;
		}
	}
	pthread_mutex_unlock(&g_hda_lock);

	uint32_t retry_delay_ms = 0u;
	if (garnet_audio_modeset_recheck_next(&g_modeset_recheck, saw_transient_modeset,
	                                      &retry_delay_ms)) {
		schedule_refresh_on_ddc_queue(retry_delay_ms);
	}

	if (!notify) {
		return;
	}
	if (policy_hid || res.topology_changed) {
		notify_property_async(kAudioObjectPlugInObject, kAudioPlugInPropertyDeviceList,
		                      kAudioObjectPropertyScopeGlobal);
		notify_property_async(kAudioObjectPlugInObject, kAudioObjectPropertyOwnedObjects,
		                      kAudioObjectPropertyScopeGlobal);
	}
	for (size_t i = 0u; i < format_changed_count; ++i) {
		if (g_host != NULL) {
			(void)g_host->RequestDeviceConfigurationChange(g_host, format_changed_dev_ids[i],
			                                               GARNET_CONFIG_CHANGE_FORMAT, NULL);
		}
	}
	for (size_t i = 0u; i < changed_ctrl_count; ++i) {
		notify_property_async(changed_vol_ids[i], kAudioLevelControlPropertyScalarValue,
		                      kAudioObjectPropertyScopeGlobal);
		notify_property_async(changed_mute_ids[i], kAudioBooleanControlPropertyValue,
		                      kAudioObjectPropertyScopeGlobal);
	}
}

static void refresh_timer_fire(void *ctx) {
	(void)ctx;
	refresh_displays_on_ddc_queue(true);
}

static void schedule_refresh_on_ddc_queue(uint32_t delay_ms) {
	if (g_refresh_timer == NULL) {
		return;
	}
	const dispatch_time_t when =
	    dispatch_time(DISPATCH_TIME_NOW, (int64_t)((uint64_t)delay_ms * NSEC_PER_MSEC));
	dispatch_source_set_timer(g_refresh_timer, when, DISPATCH_TIME_FOREVER, 5ull * NSEC_PER_MSEC);
}

static void remove_fb_interest_watch(uint64_t reg_id) {
	for (size_t i = 0u; i < g_fb_watch_count; ++i) {
		if (g_fb_watches[i].reg_id == reg_id) {
			if (g_fb_watches[i].notification != IO_OBJECT_NULL) {
				IOObjectRelease(g_fb_watches[i].notification);
			}
			for (size_t j = i + 1u; j < g_fb_watch_count; ++j) {
				g_fb_watches[j - 1u] = g_fb_watches[j];
			}
			g_fb_watch_count--;
			memset(&g_fb_watches[g_fb_watch_count], 0, sizeof(g_fb_watches[g_fb_watch_count]));
			return;
		}
	}
}

static void clear_all_fb_interest_watches(void) {
	for (size_t i = 0u; i < g_fb_watch_count; ++i) {
		if (g_fb_watches[i].notification != IO_OBJECT_NULL) {
			IOObjectRelease(g_fb_watches[i].notification);
		}
	}
	memset(g_fb_watches, 0, sizeof(g_fb_watches));
	g_fb_watch_count = 0u;
}

static void fb_interest_callback(void *refcon, io_service_t service, uint32_t message_type,
                                 void *message_argument) {
	(void)service;
	(void)message_argument;
	const uint64_t reg_id = (uint64_t)(uintptr_t)refcon;
	if (message_type == kIOMessageServiceIsTerminated) {
		remove_fb_interest_watch(reg_id);
		garnet_audio_modeset_recheck_reset(&g_modeset_recheck);
		schedule_refresh_on_ddc_queue(0u);
		return;
	}
	if (message_type == kIOMessageServicePropertyChange) {
		garnet_audio_modeset_recheck_reset(&g_modeset_recheck);
		schedule_refresh_on_ddc_queue(25u);
	}
}

static void ensure_fb_interest_watch(io_service_t fb) {
	if (fb == IO_OBJECT_NULL || g_notify_port == NULL) {
		return;
	}
	uint64_t reg_id = 0u;
	if (IORegistryEntryGetRegistryEntryID(fb, &reg_id) != KERN_SUCCESS || reg_id == 0u) {
		return;
	}
	for (size_t i = 0u; i < g_fb_watch_count; ++i) {
		if (g_fb_watches[i].reg_id == reg_id) {
			return;
		}
	}
	if (g_fb_watch_count >= GARNET_AUDIO_MAX_DISPLAYS) {
		return;
	}
	io_object_t notif = IO_OBJECT_NULL;
	if (IOServiceAddInterestNotification(g_notify_port, fb, kIOGeneralInterest,
	                                     fb_interest_callback, (void *)(uintptr_t)reg_id,
	                                     &notif) == KERN_SUCCESS &&
	    notif != IO_OBJECT_NULL) {
		g_fb_watches[g_fb_watch_count].reg_id = reg_id;
		g_fb_watches[g_fb_watch_count].notification = notif;
		g_fb_watch_count++;
	}
}

static void fb_notification_callback(void *refcon, io_iterator_t iterator) {
	(void)refcon;
	bool saw_garnet_fb = false;
	io_object_t obj = IO_OBJECT_NULL;
	while ((obj = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
		if (iterator == g_fb_matched_iter) {
			if (is_garnet_framebuffer_service(obj)) {
				ensure_fb_interest_watch(obj);
				saw_garnet_fb = true;
			}
		} else if (iterator == g_fb_terminated_iter) {
			uint64_t reg_id = 0u;
			if (IORegistryEntryGetRegistryEntryID(obj, &reg_id) == KERN_SUCCESS && reg_id != 0u) {
				remove_fb_interest_watch(reg_id);
			}
			saw_garnet_fb = true;
		}
		IOObjectRelease(obj);
	}
	if (saw_garnet_fb) {
		garnet_audio_modeset_recheck_reset(&g_modeset_recheck);
		schedule_refresh_on_ddc_queue(25u);
	}
}

static void hpd_notification_callback(void *refcon, io_iterator_t iterator) {
	(void)refcon;
	io_object_t obj = IO_OBJECT_NULL;
	while ((obj = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
		IOObjectRelease(obj);
	}
	garnet_audio_modeset_recheck_reset(&g_modeset_recheck);
	refresh_displays_on_ddc_queue(true);
}

static void hda_notification_callback(void *refcon, io_iterator_t iterator) {
	(void)refcon;
	io_object_t obj = IO_OBJECT_NULL;
	while ((obj = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
		IOObjectRelease(obj);
	}
	if (iterator == g_hda_terminated_iter) {
		pthread_mutex_lock(&g_hda_lock);
		garnet_hda_disconnect();
		pthread_mutex_unlock(&g_hda_lock);
	}
	garnet_audio_modeset_recheck_reset(&g_modeset_recheck);
	refresh_displays_on_ddc_queue(true);
}

static void fill_asbd(AudioStreamBasicDescription *asbd, uint32_t sample_rate_hz,
                      uint32_t channels) {
	memset(asbd, 0, sizeof(*asbd));
	asbd->mSampleRate = (Float64)sample_rate_hz;
	asbd->mFormatID = kAudioFormatLinearPCM;
	asbd->mFormatFlags =
	    kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
	asbd->mBytesPerPacket = channels * (uint32_t)sizeof(Float32);
	asbd->mFramesPerPacket = 1u;
	asbd->mBytesPerFrame = channels * (uint32_t)sizeof(Float32);
	asbd->mChannelsPerFrame = channels;
	asbd->mBitsPerChannel = 32u;
}

static UInt32 transport_to_coreaudio(uint32_t transport) {
	switch (transport) {
	case GARNET_AUDIO_TRANSPORT_DISPLAYPORT:
		return kAudioDeviceTransportTypeDisplayPort;
	case GARNET_AUDIO_TRANSPORT_HDMI:
		return kAudioDeviceTransportTypeHDMI;
	default:
		return kAudioDeviceTransportTypeVirtual;
	}
}

/* Forward declaration of driver interface table. */
static AudioServerPlugInDriverInterface g_driver_interface;
static AudioServerPlugInDriverInterface *g_driver_interface_ptr = &g_driver_interface;

static HRESULT GarnetAudio_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
	if (outInterface == NULL) {
		return kAudioHardwareBadObjectError;
	}
	CFUUIDRef req = CFUUIDCreateFromUUIDBytes(kCFAllocatorDefault, inUUID);
	if (req == NULL) {
		*outInterface = NULL;
		return E_NOINTERFACE;
	}
	const bool matches = CFEqual(req, IUnknownUUID) ||
	                     CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
	CFRelease(req);
	if (!matches) {
		*outInterface = NULL;
		return E_NOINTERFACE;
	}
	atomic_fetch_add_explicit(&g_ref_count, 1u, memory_order_relaxed);
	*outInterface = inDriver;
	return S_OK;
}

static ULONG GarnetAudio_AddRef(void *inDriver) {
	(void)inDriver;
	return atomic_fetch_add_explicit(&g_ref_count, 1u, memory_order_relaxed) + 1u;
}

static void teardown_notifications_on_ddc_queue(void) {
	if (g_refresh_timer != NULL) {
		dispatch_source_cancel(g_refresh_timer);
		dispatch_release(g_refresh_timer);
		g_refresh_timer = NULL;
	}
	if (g_ddc_timer != NULL) {
		dispatch_source_cancel(g_ddc_timer);
		dispatch_release(g_ddc_timer);
		g_ddc_timer = NULL;
	}
	clear_all_fb_interest_watches();
	if (g_fb_matched_iter != IO_OBJECT_NULL) {
		IOObjectRelease(g_fb_matched_iter);
		g_fb_matched_iter = IO_OBJECT_NULL;
	}
	if (g_fb_terminated_iter != IO_OBJECT_NULL) {
		IOObjectRelease(g_fb_terminated_iter);
		g_fb_terminated_iter = IO_OBJECT_NULL;
	}
	if (g_matched_iter != IO_OBJECT_NULL) {
		IOObjectRelease(g_matched_iter);
		g_matched_iter = IO_OBJECT_NULL;
	}
	if (g_terminated_iter != IO_OBJECT_NULL) {
		IOObjectRelease(g_terminated_iter);
		g_terminated_iter = IO_OBJECT_NULL;
	}
	if (g_hda_matched_iter != IO_OBJECT_NULL) {
		IOObjectRelease(g_hda_matched_iter);
		g_hda_matched_iter = IO_OBJECT_NULL;
	}
	if (g_hda_terminated_iter != IO_OBJECT_NULL) {
		IOObjectRelease(g_hda_terminated_iter);
		g_hda_terminated_iter = IO_OBJECT_NULL;
	}
	if (g_notify_port != NULL) {
		IONotificationPortDestroy(g_notify_port);
		g_notify_port = NULL;
	}
	garnet_audio_modeset_recheck_reset(&g_modeset_recheck);
}

static ULONG GarnetAudio_Release(void *inDriver) {
	(void)inDriver;
	uint32_t prev = atomic_load_explicit(&g_ref_count, memory_order_relaxed);
	while (prev > 0u) {
		if (atomic_compare_exchange_weak_explicit(&g_ref_count, &prev, prev - 1u,
		                                          memory_order_acq_rel, memory_order_relaxed)) {
			const uint32_t next = prev - 1u;
			if (next == 0u) {
				if (g_ddc_queue != NULL) {
					dispatch_sync(g_ddc_queue, ^{
						teardown_notifications_on_ddc_queue();
					});
				}
				pthread_mutex_lock(&g_hda_lock);
				garnet_hda_disconnect();
				pthread_mutex_unlock(&g_hda_lock);
			}
			return next;
		}
	}
	return 0u;
}

static OSStatus GarnetAudio_Initialize(AudioServerPlugInDriverRef inDriver,
                                       AudioServerPlugInHostRef inHost) {
	(void)inDriver;
	g_host = inHost;
	mach_timebase_info(&g_timebase);
	garnet_audio_modeset_recheck_reset(&g_modeset_recheck);

	struct garnet_audio_policy policy;
	load_policy_from_system(&policy);

	os_unfair_lock_lock(&g_state_lock);
	garnet_audio_core_init(&g_core, &policy);
	os_unfair_lock_unlock(&g_state_lock);

	g_ddc_queue = dispatch_queue_create("org.garnet.display-audio.ddc", DISPATCH_QUEUE_SERIAL);
	g_notify_queue =
	    dispatch_queue_create("org.garnet.display-audio.notify", DISPATCH_QUEUE_SERIAL);

	if (g_ddc_queue != NULL) {
		g_ddc_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0u, 0u, g_ddc_queue);
		if (g_ddc_timer != NULL) {
			dispatch_source_set_event_handler_f(g_ddc_timer, ddc_timer_fire);
			dispatch_source_set_timer(g_ddc_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0u);
			dispatch_resume(g_ddc_timer);
		}
		g_refresh_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0u, 0u, g_ddc_queue);
		if (g_refresh_timer != NULL) {
			dispatch_source_set_event_handler_f(g_refresh_timer, refresh_timer_fire);
			dispatch_source_set_timer(g_refresh_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER,
			                          0u);
			dispatch_resume(g_refresh_timer);
		}

		dispatch_sync(g_ddc_queue, ^{
			g_notify_port = IONotificationPortCreate(kIOMainPortDefault);
			if (g_notify_port != NULL) {
				IONotificationPortSetDispatchQueue(g_notify_port, g_ddc_queue);
				CFMutableDictionaryRef match_fb_add = IOServiceMatching("IOFramebuffer");
				if (match_fb_add != NULL &&
				    IOServiceAddMatchingNotification(g_notify_port, kIOMatchedNotification,
				                                     match_fb_add, fb_notification_callback, NULL,
				                                     &g_fb_matched_iter) == KERN_SUCCESS) {
					io_object_t obj = IO_OBJECT_NULL;
					while ((obj = IOIteratorNext(g_fb_matched_iter)) != IO_OBJECT_NULL) {
						if (is_garnet_framebuffer_service(obj)) {
							ensure_fb_interest_watch(obj);
						}
						IOObjectRelease(obj);
					}
				}
				CFMutableDictionaryRef match_fb_rem = IOServiceMatching("IOFramebuffer");
				if (match_fb_rem != NULL &&
				    IOServiceAddMatchingNotification(g_notify_port, kIOTerminatedNotification,
				                                     match_fb_rem, fb_notification_callback, NULL,
				                                     &g_fb_terminated_iter) == KERN_SUCCESS) {
					io_object_t obj = IO_OBJECT_NULL;
					while ((obj = IOIteratorNext(g_fb_terminated_iter)) != IO_OBJECT_NULL) {
						IOObjectRelease(obj);
					}
				}
				CFMutableDictionaryRef match_add = IOServiceMatching("AppleDisplay");
				if (match_add != NULL &&
				    IOServiceAddMatchingNotification(g_notify_port, kIOMatchedNotification,
				                                     match_add, hpd_notification_callback, NULL,
				                                     &g_matched_iter) == KERN_SUCCESS) {
					io_object_t obj = IO_OBJECT_NULL;
					while ((obj = IOIteratorNext(g_matched_iter)) != IO_OBJECT_NULL) {
						IOObjectRelease(obj);
					}
				}
				CFMutableDictionaryRef match_rem = IOServiceMatching("AppleDisplay");
				if (match_rem != NULL &&
				    IOServiceAddMatchingNotification(g_notify_port, kIOTerminatedNotification,
				                                     match_rem, hpd_notification_callback, NULL,
				                                     &g_terminated_iter) == KERN_SUCCESS) {
					io_object_t obj = IO_OBJECT_NULL;
					while ((obj = IOIteratorNext(g_terminated_iter)) != IO_OBJECT_NULL) {
						IOObjectRelease(obj);
					}
				}
				CFMutableDictionaryRef match_hda_add = IOServiceMatching("GarnetHDAU");
				if (match_hda_add != NULL &&
				    IOServiceAddMatchingNotification(g_notify_port, kIOMatchedNotification,
				                                     match_hda_add, hda_notification_callback,
				                                     NULL, &g_hda_matched_iter) == KERN_SUCCESS) {
					io_object_t obj = IO_OBJECT_NULL;
					while ((obj = IOIteratorNext(g_hda_matched_iter)) != IO_OBJECT_NULL) {
						IOObjectRelease(obj);
					}
				}
				CFMutableDictionaryRef match_hda_rem = IOServiceMatching("GarnetHDAU");
				if (match_hda_rem != NULL &&
				    IOServiceAddMatchingNotification(g_notify_port, kIOTerminatedNotification,
				                                     match_hda_rem, hda_notification_callback,
				                                     NULL, &g_hda_terminated_iter) == KERN_SUCCESS) {
					io_object_t obj = IO_OBJECT_NULL;
					while ((obj = IOIteratorNext(g_hda_terminated_iter)) != IO_OBJECT_NULL) {
						IOObjectRelease(obj);
					}
				}
			}
			refresh_displays_on_ddc_queue(false);
		});
	}

	return kAudioHardwareNoError;
}

static OSStatus GarnetAudio_CreateDevice(AudioServerPlugInDriverRef inDriver,
                                         CFDictionaryRef inDescription,
                                         const AudioServerPlugInClientInfo *inClientInfo,
                                         AudioObjectID *outDeviceObjectID) {
	(void)inDriver;
	(void)inDescription;
	(void)inClientInfo;
	(void)outDeviceObjectID;
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus GarnetAudio_DestroyDevice(AudioServerPlugInDriverRef inDriver,
                                          AudioObjectID inDeviceObjectID) {
	(void)inDriver;
	(void)inDeviceObjectID;
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus GarnetAudio_AddDeviceClient(AudioServerPlugInDriverRef inDriver,
                                            AudioObjectID inDeviceObjectID,
                                            const AudioServerPlugInClientInfo *inClientInfo) {
	(void)inDriver;
	(void)inDeviceObjectID;
	(void)inClientInfo;
	return kAudioHardwareNoError;
}

static OSStatus GarnetAudio_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver,
                                               AudioObjectID inDeviceObjectID,
                                               const AudioServerPlugInClientInfo *inClientInfo) {
	(void)inDriver;
	(void)inDeviceObjectID;
	(void)inClientInfo;
	return kAudioHardwareNoError;
}

static OSStatus GarnetAudio_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver,
                                                             AudioObjectID inDeviceObjectID,
                                                             UInt64 inChangeAction,
                                                             void *inChangeInfo) {
	(void)inDriver;
	uint32_t slot = 0u;
	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	if (!garnet_audio_decode_object_id(inDeviceObjectID, &slot, &kind) ||
	    kind != GARNET_AUDIO_OBJ_DEVICE) {
		return kAudioHardwareBadObjectError;
	}

	if (inChangeAction == GARNET_CONFIG_CHANGE_SAMPLE_RATE) {
		const uint32_t rate_hz = (uint32_t)(uintptr_t)inChangeInfo;
		struct garnet_audio_device_state snap;
		pthread_mutex_lock(&g_hda_lock);
		os_unfair_lock_lock(&g_state_lock);
		const bool ok = garnet_audio_set_nominal_sample_rate(&g_core, slot, rate_hz);
		if (ok) {
			snap = g_core.devices[slot];
		}
		os_unfair_lock_unlock(&g_state_lock);
		if (!ok) {
			pthread_mutex_unlock(&g_hda_lock);
			return kAudioDeviceUnsupportedFormatError;
		}
		const bool was_running = (g_io_client_counts[slot] > 0u);
		quiesce_rt_slot(&g_rt_slots[slot]);
		garnet_hda_stop_slot(slot);
		atomic_store_explicit(&g_rt_slots[slot].sample_rate_hz, rate_hz, memory_order_release);
		atomic_store_explicit(&g_rt_slots[slot].write_initialized, 0u, memory_order_release);
		atomic_store_explicit(&g_rt_slots[slot].anchor_host_time, mach_absolute_time(),
		                      memory_order_release);
		atomic_fetch_add_explicit(&g_rt_slots[slot].timestamp_seed, 1u, memory_order_relaxed);
		if (was_running && garnet_hda_connect() && garnet_hda_start_slot(slot, &snap)) {
			atomic_store_explicit(&g_rt_slots[slot].io_running, 1u, memory_order_seq_cst);
		}
		pthread_mutex_unlock(&g_hda_lock);
		notify_property_async(inDeviceObjectID, kAudioDevicePropertyNominalSampleRate,
		                      kAudioObjectPropertyScopeGlobal);
		notify_property_async(snap.stream_object_id, kAudioStreamPropertyVirtualFormat,
		                      kAudioObjectPropertyScopeGlobal);
		notify_property_async(snap.stream_object_id, kAudioStreamPropertyPhysicalFormat,
		                      kAudioObjectPropertyScopeGlobal);
		return kAudioHardwareNoError;
	}
	if (inChangeAction == GARNET_CONFIG_CHANGE_FORMAT) {
		struct garnet_audio_device_state snap;
		pthread_mutex_lock(&g_hda_lock);
		os_unfair_lock_lock(&g_state_lock);
		const struct garnet_audio_device_state *dev =
		    garnet_audio_find_device_by_slot(&g_core, slot);
		const bool has_dev = (dev != NULL);
		if (has_dev) {
			snap = *dev;
		}
		os_unfair_lock_unlock(&g_state_lock);
		if (!has_dev) {
			pthread_mutex_unlock(&g_hda_lock);
			return kAudioHardwareBadObjectError;
		}
		const bool was_running = (g_io_client_counts[slot] > 0u);
		quiesce_rt_slot(&g_rt_slots[slot]);
		garnet_hda_stop_slot(slot);
		atomic_store_explicit(&g_rt_slots[slot].sample_rate_hz, snap.nominal_sample_rate,
		                      memory_order_release);
		atomic_store_explicit(&g_rt_slots[slot].channels, snap.max_channels,
		                      memory_order_release);
		atomic_store_explicit(&g_rt_slots[slot].buffer_frames,
		                      garnet_hda_buffer_frames_for_channels(snap.max_channels),
		                      memory_order_release);
		atomic_store_explicit(&g_rt_slots[slot].hda_channels,
		                      garnet_hda_even_channels(snap.max_channels),
		                      memory_order_release);
		atomic_store_explicit(&g_rt_slots[slot].write_initialized, 0u, memory_order_release);
		atomic_store_explicit(&g_rt_slots[slot].anchor_host_time, mach_absolute_time(),
		                      memory_order_release);
		atomic_fetch_add_explicit(&g_rt_slots[slot].timestamp_seed, 1u, memory_order_relaxed);
		if (was_running && garnet_hda_connect() && garnet_hda_start_slot(slot, &snap)) {
			atomic_store_explicit(&g_rt_slots[slot].io_running, 1u, memory_order_seq_cst);
		}
		pthread_mutex_unlock(&g_hda_lock);
		notify_property_async(inDeviceObjectID, kAudioDevicePropertyNominalSampleRate,
		                      kAudioObjectPropertyScopeGlobal);
		notify_property_async(inDeviceObjectID, kAudioDevicePropertyZeroTimeStampPeriod,
		                      kAudioObjectPropertyScopeGlobal);
		notify_property_async(inDeviceObjectID, kAudioDevicePropertyPreferredChannelLayout,
		                      kAudioObjectPropertyScopeGlobal);
		notify_property_async(snap.stream_object_id, kAudioStreamPropertyVirtualFormat,
		                      kAudioObjectPropertyScopeGlobal);
		notify_property_async(snap.stream_object_id, kAudioStreamPropertyPhysicalFormat,
		                      kAudioObjectPropertyScopeGlobal);
		return kAudioHardwareNoError;
	}
	return kAudioHardwareNoError;
}

static OSStatus GarnetAudio_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver,
                                                           AudioObjectID inDeviceObjectID,
                                                           UInt64 inChangeAction,
                                                           void *inChangeInfo) {
	(void)inDriver;
	(void)inDeviceObjectID;
	(void)inChangeAction;
	(void)inChangeInfo;
	return kAudioHardwareNoError;
}

static Boolean GarnetAudio_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                       pid_t inClientProcessID,
                                       const AudioObjectPropertyAddress *inAddress) {
	(void)inDriver;
	(void)inClientProcessID;
	if (inAddress == NULL) {
		return false;
	}

	if (inObjectID == kAudioObjectPlugInObject) {
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
		case kAudioObjectPropertyOwner:
		case kAudioObjectPropertyManufacturer:
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList:
		case kAudioPlugInPropertyTranslateUIDToDevice:
		case kAudioPlugInPropertyResourceBundle:
			return true;
		default:
			return false;
		}
	}

	uint32_t slot = 0u;
	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	if (!garnet_audio_decode_object_id(inObjectID, &slot, &kind)) {
		return false;
	}

	os_unfair_lock_lock(&g_state_lock);
	const bool active = (garnet_audio_find_device_by_slot(&g_core, slot) != NULL);
	os_unfair_lock_unlock(&g_state_lock);
	if (!active) {
		return false;
	}

	switch (kind) {
	case GARNET_AUDIO_OBJ_DEVICE:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
		case kAudioObjectPropertyOwner:
		case kAudioObjectPropertyName:
		case kAudioObjectPropertyManufacturer:
		case kAudioObjectPropertyOwnedObjects:
		case kAudioObjectPropertyControlList:
		case kAudioDevicePropertyDeviceUID:
		case kAudioDevicePropertyModelUID:
		case kAudioDevicePropertyTransportType:
		case kAudioDevicePropertyRelatedDevices:
		case kAudioDevicePropertyClockDomain:
		case kAudioDevicePropertyDeviceIsAlive:
		case kAudioDevicePropertyDeviceIsRunning:
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
		case kAudioDevicePropertyLatency:
		case kAudioDevicePropertyStreams:
		case kAudioDevicePropertySafetyOffset:
		case kAudioDevicePropertyNominalSampleRate:
		case kAudioDevicePropertyAvailableNominalSampleRates:
		case kAudioDevicePropertyIsHidden:
		case kAudioDevicePropertyPreferredChannelsForStereo:
		case kAudioDevicePropertyPreferredChannelLayout:
		case kAudioDevicePropertyZeroTimeStampPeriod:
			return true;
		default:
			return false;
		}

	case GARNET_AUDIO_OBJ_STREAM:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
		case kAudioObjectPropertyOwner:
		case kAudioStreamPropertyIsActive:
		case kAudioStreamPropertyDirection:
		case kAudioStreamPropertyTerminalType:
		case kAudioStreamPropertyStartingChannel:
		case kAudioStreamPropertyLatency:
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyPhysicalFormat:
		case kAudioStreamPropertyAvailablePhysicalFormats:
			return true;
		default:
			return false;
		}

	case GARNET_AUDIO_OBJ_VOLUME:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
		case kAudioObjectPropertyOwner:
		case kAudioControlPropertyScope:
		case kAudioControlPropertyElement:
		case kAudioLevelControlPropertyScalarValue:
		case kAudioLevelControlPropertyDecibelValue:
		case kAudioLevelControlPropertyDecibelRange:
		case kAudioLevelControlPropertyConvertScalarToDecibels:
		case kAudioLevelControlPropertyConvertDecibelsToScalar:
			return true;
		default:
			return false;
		}

	case GARNET_AUDIO_OBJ_MUTE:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
		case kAudioObjectPropertyOwner:
		case kAudioControlPropertyScope:
		case kAudioControlPropertyElement:
		case kAudioBooleanControlPropertyValue:
			return true;
		default:
			return false;
		}

	default:
		return false;
	}
}

static OSStatus GarnetAudio_IsPropertySettable(AudioServerPlugInDriverRef inDriver,
                                               AudioObjectID inObjectID, pid_t inClientProcessID,
                                               const AudioObjectPropertyAddress *inAddress,
                                               Boolean *outIsSettable) {
	(void)inDriver;
	(void)inClientProcessID;
	if (inAddress == NULL || outIsSettable == NULL) {
		return kAudioHardwareIllegalOperationError;
	}
	*outIsSettable = false;

	uint32_t slot = 0u;
	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	if (!garnet_audio_decode_object_id(inObjectID, &slot, &kind)) {
		return (inObjectID == kAudioObjectPlugInObject) ? kAudioHardwareNoError
		                                                : kAudioHardwareBadObjectError;
	}

	if (kind == GARNET_AUDIO_OBJ_DEVICE &&
	    inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
		*outIsSettable = true;
	} else if (kind == GARNET_AUDIO_OBJ_VOLUME &&
	           (inAddress->mSelector == kAudioLevelControlPropertyScalarValue ||
	            inAddress->mSelector == kAudioLevelControlPropertyDecibelValue)) {
		*outIsSettable = true;
	} else if (kind == GARNET_AUDIO_OBJ_MUTE &&
	           inAddress->mSelector == kAudioBooleanControlPropertyValue) {
		*outIsSettable = true;
	}
	return kAudioHardwareNoError;
}

static OSStatus GarnetAudio_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver,
                                                AudioObjectID inObjectID, pid_t inClientProcessID,
                                                const AudioObjectPropertyAddress *inAddress,
                                                UInt32 inQualifierDataSize,
                                                const void *inQualifierData, UInt32 *outDataSize) {
	(void)inDriver;
	(void)inClientProcessID;
	(void)inQualifierDataSize;
	(void)inQualifierData;
	if (inAddress == NULL || outDataSize == NULL) {
		return kAudioHardwareIllegalOperationError;
	}

	if (inObjectID == kAudioObjectPlugInObject) {
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
		case kAudioPlugInPropertyTranslateUIDToDevice:
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyManufacturer:
		case kAudioPlugInPropertyResourceBundle:
			*outDataSize = (UInt32)sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList: {
			os_unfair_lock_lock(&g_state_lock);
			const uint32_t n = garnet_audio_active_device_ids(&g_core, NULL, 0u);
			os_unfair_lock_unlock(&g_state_lock);
			*outDataSize = (UInt32)(n * sizeof(AudioObjectID));
			return kAudioHardwareNoError;
		}
		default:
			return kAudioHardwareUnknownPropertyError;
		}
	}

	uint32_t slot = 0u;
	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	if (!garnet_audio_decode_object_id(inObjectID, &slot, &kind)) {
		return kAudioHardwareBadObjectError;
	}

	os_unfair_lock_lock(&g_state_lock);
	const struct garnet_audio_device_state *dev = garnet_audio_find_device_by_slot(&g_core, slot);
	if (dev == NULL) {
		os_unfair_lock_unlock(&g_state_lock);
		return kAudioHardwareBadObjectError;
	}
	const uint32_t rate_count = garnet_audio_enumerate_rates(dev->sample_rate_mask, NULL, 0u);
	const uint32_t channels = dev->max_channels;
	os_unfair_lock_unlock(&g_state_lock);

	switch (kind) {
	case GARNET_AUDIO_OBJ_DEVICE:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
		case kAudioDevicePropertyRelatedDevices:
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyName:
		case kAudioObjectPropertyManufacturer:
		case kAudioDevicePropertyDeviceUID:
		case kAudioDevicePropertyModelUID:
			*outDataSize = (UInt32)sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwnedObjects:
			*outDataSize = (inAddress->mScope == kAudioObjectPropertyScopeInput)
			                   ? 0u
			                   : (UInt32)(3u * sizeof(AudioObjectID));
			return kAudioHardwareNoError;
		case kAudioObjectPropertyControlList:
			*outDataSize = (inAddress->mScope == kAudioObjectPropertyScopeInput)
			                   ? 0u
			                   : (UInt32)(2u * sizeof(AudioObjectID));
			return kAudioHardwareNoError;
		case kAudioDevicePropertyStreams:
			*outDataSize = (inAddress->mScope == kAudioObjectPropertyScopeInput)
			                   ? 0u
			                   : (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyTransportType:
		case kAudioDevicePropertyClockDomain:
		case kAudioDevicePropertyDeviceIsAlive:
		case kAudioDevicePropertyDeviceIsRunning:
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
		case kAudioDevicePropertyLatency:
		case kAudioDevicePropertySafetyOffset:
		case kAudioDevicePropertyIsHidden:
		case kAudioDevicePropertyZeroTimeStampPeriod:
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyNominalSampleRate:
			*outDataSize = (UInt32)sizeof(Float64);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyAvailableNominalSampleRates:
			*outDataSize = (UInt32)(rate_count * sizeof(AudioValueRange));
			return kAudioHardwareNoError;
		case kAudioDevicePropertyPreferredChannelsForStereo:
			*outDataSize = (UInt32)(2u * sizeof(UInt32));
			return kAudioHardwareNoError;
		case kAudioDevicePropertyPreferredChannelLayout:
			*outDataSize = channel_layout_size(channels);
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}

	case GARNET_AUDIO_OBJ_STREAM:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyIsActive:
		case kAudioStreamPropertyDirection:
		case kAudioStreamPropertyTerminalType:
		case kAudioStreamPropertyStartingChannel:
		case kAudioStreamPropertyLatency:
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat:
			*outDataSize = (UInt32)sizeof(AudioStreamBasicDescription);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats:
			*outDataSize = (UInt32)(rate_count * sizeof(AudioStreamRangedDescription));
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}

	case GARNET_AUDIO_OBJ_VOLUME:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioControlPropertyScope:
		case kAudioControlPropertyElement:
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyScalarValue:
		case kAudioLevelControlPropertyDecibelValue:
		case kAudioLevelControlPropertyConvertScalarToDecibels:
		case kAudioLevelControlPropertyConvertDecibelsToScalar:
			*outDataSize = (UInt32)sizeof(Float32);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyDecibelRange:
			*outDataSize = (UInt32)sizeof(AudioValueRange);
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}

	case GARNET_AUDIO_OBJ_MUTE:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
		case kAudioObjectPropertyClass:
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioControlPropertyScope:
		case kAudioControlPropertyElement:
		case kAudioBooleanControlPropertyValue:
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}

	default:
		return kAudioHardwareBadObjectError;
	}
}

static OSStatus GarnetAudio_GetPropertyData(AudioServerPlugInDriverRef inDriver,
                                            AudioObjectID inObjectID, pid_t inClientProcessID,
                                            const AudioObjectPropertyAddress *inAddress,
                                            UInt32 inQualifierDataSize,
                                            const void *inQualifierData, UInt32 inDataSize,
                                            UInt32 *outDataSize, void *outData) {
	(void)inDriver;
	(void)inClientProcessID;
	if (inAddress == NULL || outDataSize == NULL || outData == NULL) {
		return kAudioHardwareIllegalOperationError;
	}

	if (inObjectID == kAudioObjectPlugInObject) {
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			if (inDataSize < sizeof(AudioClassID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioClassID *)outData) = kAudioObjectClassID;
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyClass:
			if (inDataSize < sizeof(AudioClassID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioClassID *)outData) = kAudioPlugInClassID;
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			if (inDataSize < sizeof(AudioObjectID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioObjectID *)outData) = kAudioObjectUnknown;
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyManufacturer:
			if (inDataSize < sizeof(CFStringRef)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((CFStringRef *)outData) = CFSTR("Garnet");
			*outDataSize = (UInt32)sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioPlugInPropertyResourceBundle:
			if (inDataSize < sizeof(CFStringRef)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((CFStringRef *)outData) = CFSTR("");
			*outDataSize = (UInt32)sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList: {
			const uint32_t max_ids = inDataSize / (uint32_t)sizeof(AudioObjectID);
			uint32_t ids[GARNET_AUDIO_MAX_DISPLAYS];
			os_unfair_lock_lock(&g_state_lock);
			const uint32_t n = garnet_audio_active_device_ids(&g_core, ids,
			                                                  GARNET_AUDIO_MAX_DISPLAYS);
			os_unfair_lock_unlock(&g_state_lock);
			const uint32_t to_copy = (n < max_ids) ? n : max_ids;
			for (uint32_t i = 0u; i < to_copy; ++i) {
				((AudioObjectID *)outData)[i] = ids[i];
			}
			*outDataSize = (UInt32)(to_copy * sizeof(AudioObjectID));
			return kAudioHardwareNoError;
		}
		case kAudioPlugInPropertyTranslateUIDToDevice: {
			if (inDataSize < sizeof(AudioObjectID) || inQualifierDataSize < sizeof(CFStringRef) ||
			    inQualifierData == NULL) {
				return kAudioHardwareBadPropertySizeError;
			}
			CFStringRef uid_cf = *((const CFStringRef *)inQualifierData);
			char uid_buf[GARNET_AUDIO_UID_MAX];
			AudioObjectID dev_id = kAudioObjectUnknown;
			if (uid_cf != NULL && CFStringGetCString(uid_cf, uid_buf, (CFIndex)sizeof(uid_buf),
			                                         kCFStringEncodingUTF8)) {
				os_unfair_lock_lock(&g_state_lock);
				const struct garnet_audio_device_state *dev =
				    garnet_audio_find_device_by_uid(&g_core, uid_buf);
				if (dev != NULL) {
					dev_id = dev->device_object_id;
				}
				os_unfair_lock_unlock(&g_state_lock);
			}
			*((AudioObjectID *)outData) = dev_id;
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		}
		default:
			return kAudioHardwareUnknownPropertyError;
		}
	}

	uint32_t slot = 0u;
	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	if (!garnet_audio_decode_object_id(inObjectID, &slot, &kind)) {
		return kAudioHardwareBadObjectError;
	}

	struct garnet_audio_device_state snap;
	float min_db = GARNET_AUDIO_DEFAULT_MIN_DB;
	float max_db = GARNET_AUDIO_DEFAULT_MAX_DB;
	os_unfair_lock_lock(&g_state_lock);
	const struct garnet_audio_device_state *dev = garnet_audio_find_device_by_slot(&g_core, slot);
	if (dev == NULL) {
		os_unfair_lock_unlock(&g_state_lock);
		return kAudioHardwareBadObjectError;
	}
	snap = *dev;
	min_db = g_core.policy.min_db;
	max_db = g_core.policy.max_db;
	os_unfair_lock_unlock(&g_state_lock);

	switch (kind) {
	case GARNET_AUDIO_OBJ_DEVICE:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			if (inDataSize < sizeof(AudioClassID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioClassID *)outData) = kAudioObjectClassID;
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyClass:
			if (inDataSize < sizeof(AudioClassID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioClassID *)outData) = kAudioDeviceClassID;
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			if (inDataSize < sizeof(AudioObjectID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioObjectID *)outData) = kAudioObjectPlugInObject;
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyName: {
			if (inDataSize < sizeof(CFStringRef)) {
				return kAudioHardwareBadPropertySizeError;
			}
			CFStringRef name_cf =
			    CFStringCreateWithCString(kCFAllocatorDefault, snap.name, kCFStringEncodingUTF8);
			if (name_cf == NULL) {
				name_cf = CFSTR("Garnet Display");
				CFRetain(name_cf);
			}
			*((CFStringRef *)outData) = name_cf;
			*outDataSize = (UInt32)sizeof(CFStringRef);
			return kAudioHardwareNoError;
		}
		case kAudioObjectPropertyManufacturer:
			if (inDataSize < sizeof(CFStringRef)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((CFStringRef *)outData) = CFSTR("Garnet");
			*outDataSize = (UInt32)sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyDeviceUID: {
			if (inDataSize < sizeof(CFStringRef)) {
				return kAudioHardwareBadPropertySizeError;
			}
			CFStringRef uid_cf =
			    CFStringCreateWithCString(kCFAllocatorDefault, snap.uid, kCFStringEncodingUTF8);
			if (uid_cf == NULL) {
				uid_cf = CFSTR("org.garnet.display-audio.fallback");
				CFRetain(uid_cf);
			}
			*((CFStringRef *)outData) = uid_cf;
			*outDataSize = (UInt32)sizeof(CFStringRef);
			return kAudioHardwareNoError;
		}
		case kAudioDevicePropertyModelUID:
			if (inDataSize < sizeof(CFStringRef)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((CFStringRef *)outData) = CFSTR("org.garnet.display-audio.model");
			*outDataSize = (UInt32)sizeof(CFStringRef);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwnedObjects: {
			if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
				*outDataSize = 0u;
				return kAudioHardwareNoError;
			}
			const AudioObjectID objs[3] = {
				snap.stream_object_id,
				snap.volume_object_id,
				snap.mute_object_id,
			};
			const uint32_t max_n = inDataSize / (uint32_t)sizeof(AudioObjectID);
			const uint32_t to_copy = (3u < max_n) ? 3u : max_n;
			memcpy(outData, objs, (size_t)to_copy * sizeof(AudioObjectID));
			*outDataSize = (UInt32)(to_copy * sizeof(AudioObjectID));
			return kAudioHardwareNoError;
		}
		case kAudioObjectPropertyControlList: {
			if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
				*outDataSize = 0u;
				return kAudioHardwareNoError;
			}
			const AudioObjectID ctrls[2] = {
				snap.volume_object_id,
				snap.mute_object_id,
			};
			const uint32_t max_n = inDataSize / (uint32_t)sizeof(AudioObjectID);
			const uint32_t to_copy = (2u < max_n) ? 2u : max_n;
			memcpy(outData, ctrls, (size_t)to_copy * sizeof(AudioObjectID));
			*outDataSize = (UInt32)(to_copy * sizeof(AudioObjectID));
			return kAudioHardwareNoError;
		}
		case kAudioDevicePropertyStreams:
			if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
				*outDataSize = 0u;
				return kAudioHardwareNoError;
			}
			if (inDataSize < sizeof(AudioObjectID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioObjectID *)outData) = snap.stream_object_id;
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyRelatedDevices:
			if (inDataSize < sizeof(AudioObjectID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioObjectID *)outData) = snap.device_object_id;
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyTransportType:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = transport_to_coreaudio(snap.transport);
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyClockDomain:
		case kAudioDevicePropertyLatency:
		case kAudioDevicePropertyIsHidden:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = 0u;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyDeviceIsAlive:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = 1u;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyDeviceIsRunning:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) =
			    atomic_load_explicit(&g_rt_slots[slot].io_running, memory_order_acquire) != 0u ? 1u
			                                                                                   : 0u;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = (inAddress->mScope == kAudioObjectPropertyScopeInput) ? 0u : 1u;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertySafetyOffset:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = GARNET_SAFETY_OFFSET_FRAMES;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyZeroTimeStampPeriod: {
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			const uint32_t period_frames =
			    atomic_load_explicit(&g_rt_slots[slot].buffer_frames, memory_order_acquire);
			*((UInt32 *)outData) = period_frames
			                           ? period_frames
			                           : garnet_hda_buffer_frames_for_channels(snap.max_channels);
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		}
		case kAudioDevicePropertyNominalSampleRate:
			if (inDataSize < sizeof(Float64)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((Float64 *)outData) = (Float64)snap.nominal_sample_rate;
			*outDataSize = (UInt32)sizeof(Float64);
			return kAudioHardwareNoError;
		case kAudioDevicePropertyAvailableNominalSampleRates: {
			uint32_t rates[8];
			const uint32_t n = garnet_audio_enumerate_rates(snap.sample_rate_mask, rates, 8u);
			const uint32_t max_n = inDataSize / (uint32_t)sizeof(AudioValueRange);
			const uint32_t to_copy = (n < max_n) ? n : max_n;
			AudioValueRange *ranges = (AudioValueRange *)outData;
			for (uint32_t i = 0u; i < to_copy; ++i) {
				ranges[i].mMinimum = (Float64)rates[i];
				ranges[i].mMaximum = (Float64)rates[i];
			}
			*outDataSize = (UInt32)(to_copy * sizeof(AudioValueRange));
			return kAudioHardwareNoError;
		}
		case kAudioDevicePropertyPreferredChannelsForStereo:
			if (inDataSize < 2u * sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			((UInt32 *)outData)[0] = 1u;
			((UInt32 *)outData)[1] = 2u;
			*outDataSize = (UInt32)(2u * sizeof(UInt32));
			return kAudioHardwareNoError;
		case kAudioDevicePropertyPreferredChannelLayout: {
			const UInt32 needed = channel_layout_size(snap.max_channels);
			if (inDataSize < needed) {
				return kAudioHardwareBadPropertySizeError;
			}
			AudioChannelLayout *layout = (AudioChannelLayout *)outData;
			memset(layout, 0, needed);
			if (snap.max_channels == 2u) {
				layout->mChannelLayoutTag = kAudioChannelLayoutTag_Stereo;
			} else {
				layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
				layout->mNumberChannelDescriptions = snap.max_channels;
				for (UInt32 i = 0u; i < snap.max_channels; ++i) {
					layout->mChannelDescriptions[i].mChannelLabel = garnet_hda_channel_label(i);
				}
			}
			*outDataSize = needed;
			return kAudioHardwareNoError;
		}
		default:
			return kAudioHardwareUnknownPropertyError;
		}

	case GARNET_AUDIO_OBJ_STREAM:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			if (inDataSize < sizeof(AudioClassID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioClassID *)outData) = kAudioObjectClassID;
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyClass:
			if (inDataSize < sizeof(AudioClassID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioClassID *)outData) = kAudioStreamClassID;
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			if (inDataSize < sizeof(AudioObjectID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioObjectID *)outData) = snap.device_object_id;
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyIsActive:
		case kAudioStreamPropertyStartingChannel:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = 1u;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyDirection:
		case kAudioStreamPropertyLatency:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = 0u;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyTerminalType:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = kAudioStreamTerminalTypeSpeaker;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat:
			if (inDataSize < sizeof(AudioStreamBasicDescription)) {
				return kAudioHardwareBadPropertySizeError;
			}
			fill_asbd((AudioStreamBasicDescription *)outData, snap.nominal_sample_rate,
			          snap.max_channels);
			*outDataSize = (UInt32)sizeof(AudioStreamBasicDescription);
			return kAudioHardwareNoError;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats: {
			uint32_t rates[8];
			const uint32_t n = garnet_audio_enumerate_rates(snap.sample_rate_mask, rates, 8u);
			const uint32_t max_n = inDataSize / (uint32_t)sizeof(AudioStreamRangedDescription);
			const uint32_t to_copy = (n < max_n) ? n : max_n;
			AudioStreamRangedDescription *descs = (AudioStreamRangedDescription *)outData;
			for (uint32_t i = 0u; i < to_copy; ++i) {
				fill_asbd(&descs[i].mFormat, rates[i], snap.max_channels);
				descs[i].mSampleRateRange.mMinimum = (Float64)rates[i];
				descs[i].mSampleRateRange.mMaximum = (Float64)rates[i];
			}
			*outDataSize = (UInt32)(to_copy * sizeof(AudioStreamRangedDescription));
			return kAudioHardwareNoError;
		}
		default:
			return kAudioHardwareUnknownPropertyError;
		}

	case GARNET_AUDIO_OBJ_VOLUME:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			if (inDataSize < sizeof(AudioClassID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioClassID *)outData) = kAudioLevelControlClassID;
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyClass:
			if (inDataSize < sizeof(AudioClassID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioClassID *)outData) = kAudioVolumeControlClassID;
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			if (inDataSize < sizeof(AudioObjectID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioObjectID *)outData) = snap.device_object_id;
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioControlPropertyScope:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = kAudioObjectPropertyScopeOutput;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioControlPropertyElement:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = kAudioObjectPropertyElementMain;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyScalarValue:
			if (inDataSize < sizeof(Float32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((Float32 *)outData) = snap.volume_scalar;
			*outDataSize = (UInt32)sizeof(Float32);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyDecibelValue:
			if (inDataSize < sizeof(Float32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((Float32 *)outData) = garnet_audio_scalar_to_db(snap.volume_scalar, min_db, max_db);
			*outDataSize = (UInt32)sizeof(Float32);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyDecibelRange:
			if (inDataSize < sizeof(AudioValueRange)) {
				return kAudioHardwareBadPropertySizeError;
			}
			((AudioValueRange *)outData)->mMinimum = (Float64)min_db;
			((AudioValueRange *)outData)->mMaximum = (Float64)max_db;
			*outDataSize = (UInt32)sizeof(AudioValueRange);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyConvertScalarToDecibels:
			if (inDataSize < sizeof(Float32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((Float32 *)outData) =
			    garnet_audio_scalar_to_db(*((const Float32 *)outData), min_db, max_db);
			*outDataSize = (UInt32)sizeof(Float32);
			return kAudioHardwareNoError;
		case kAudioLevelControlPropertyConvertDecibelsToScalar:
			if (inDataSize < sizeof(Float32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((Float32 *)outData) =
			    garnet_audio_db_to_scalar(*((const Float32 *)outData), min_db, max_db);
			*outDataSize = (UInt32)sizeof(Float32);
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}

	case GARNET_AUDIO_OBJ_MUTE:
		switch (inAddress->mSelector) {
		case kAudioObjectPropertyBaseClass:
			if (inDataSize < sizeof(AudioClassID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioClassID *)outData) = kAudioBooleanControlClassID;
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyClass:
			if (inDataSize < sizeof(AudioClassID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioClassID *)outData) = kAudioMuteControlClassID;
			*outDataSize = (UInt32)sizeof(AudioClassID);
			return kAudioHardwareNoError;
		case kAudioObjectPropertyOwner:
			if (inDataSize < sizeof(AudioObjectID)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((AudioObjectID *)outData) = snap.device_object_id;
			*outDataSize = (UInt32)sizeof(AudioObjectID);
			return kAudioHardwareNoError;
		case kAudioControlPropertyScope:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = kAudioObjectPropertyScopeOutput;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioControlPropertyElement:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = kAudioObjectPropertyElementMain;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		case kAudioBooleanControlPropertyValue:
			if (inDataSize < sizeof(UInt32)) {
				return kAudioHardwareBadPropertySizeError;
			}
			*((UInt32 *)outData) = snap.muted ? 1u : 0u;
			*outDataSize = (UInt32)sizeof(UInt32);
			return kAudioHardwareNoError;
		default:
			return kAudioHardwareUnknownPropertyError;
		}

	default:
		return kAudioHardwareBadObjectError;
	}
}

static OSStatus GarnetAudio_SetPropertyData(AudioServerPlugInDriverRef inDriver,
                                            AudioObjectID inObjectID, pid_t inClientProcessID,
                                            const AudioObjectPropertyAddress *inAddress,
                                            UInt32 inQualifierDataSize,
                                            const void *inQualifierData, UInt32 inDataSize,
                                            const void *inData) {
	(void)inDriver;
	(void)inClientProcessID;
	(void)inQualifierDataSize;
	(void)inQualifierData;
	if (inAddress == NULL || inData == NULL) {
		return kAudioHardwareIllegalOperationError;
	}

	uint32_t slot = 0u;
	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	if (!garnet_audio_decode_object_id(inObjectID, &slot, &kind)) {
		return kAudioHardwareBadObjectError;
	}

	const uint64_t now_ms = monotonic_now_ms();

	if (kind == GARNET_AUDIO_OBJ_DEVICE &&
	    inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
		if (inDataSize < sizeof(Float64)) {
			return kAudioHardwareBadPropertySizeError;
		}
		const Float64 raw_rate = *((const Float64 *)inData);
		if (!isfinite(raw_rate) || raw_rate <= 0.0 || raw_rate > 1e7) {
			return kAudioDeviceUnsupportedFormatError;
		}
		const uint32_t rate_hz = (uint32_t)(raw_rate + 0.5);
		os_unfair_lock_lock(&g_state_lock);
		const struct garnet_audio_device_state *dev =
		    garnet_audio_find_device_by_slot(&g_core, slot);
		const bool supported =
		    (dev != NULL && garnet_audio_is_rate_supported(dev->sample_rate_mask, rate_hz));
		os_unfair_lock_unlock(&g_state_lock);
		if (!supported) {
			return kAudioDeviceUnsupportedFormatError;
		}
		if (g_host != NULL) {
			return g_host->RequestDeviceConfigurationChange(
			    g_host, inObjectID, GARNET_CONFIG_CHANGE_SAMPLE_RATE, (void *)(uintptr_t)rate_hz);
		}
		return kAudioHardwareNoError;
	}

	if (kind == GARNET_AUDIO_OBJ_VOLUME &&
	    (inAddress->mSelector == kAudioLevelControlPropertyScalarValue ||
	     inAddress->mSelector == kAudioLevelControlPropertyDecibelValue)) {
		if (inDataSize < sizeof(Float32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		const Float32 val = *((const Float32 *)inData);
		bool mute_changed = false;
		AudioObjectID mute_id = kAudioObjectUnknown;

		os_unfair_lock_lock(&g_state_lock);
		const bool ok =
		    (inAddress->mSelector == kAudioLevelControlPropertyScalarValue)
		        ? garnet_audio_set_volume_scalar(&g_core, slot, val, now_ms, &mute_changed)
		        : garnet_audio_set_volume_db(&g_core, slot, val, now_ms, &mute_changed);
		if (ok) {
			mute_id = g_core.devices[slot].mute_object_id;
			publish_gain_locked(slot);
			arm_ddc_timer_locked(now_ms);
		}
		os_unfair_lock_unlock(&g_state_lock);
		if (!ok) {
			return kAudioHardwareBadObjectError;
		}

		notify_property_async(inObjectID, kAudioLevelControlPropertyScalarValue,
		                      kAudioObjectPropertyScopeGlobal);
		notify_property_async(inObjectID, kAudioLevelControlPropertyDecibelValue,
		                      kAudioObjectPropertyScopeGlobal);
		if (mute_changed && mute_id != kAudioObjectUnknown) {
			notify_property_async(mute_id, kAudioBooleanControlPropertyValue,
			                      kAudioObjectPropertyScopeGlobal);
		}
		return kAudioHardwareNoError;
	}

	if (kind == GARNET_AUDIO_OBJ_MUTE &&
	    inAddress->mSelector == kAudioBooleanControlPropertyValue) {
		if (inDataSize < sizeof(UInt32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		const bool muted = (*((const UInt32 *)inData) != 0u);
		bool vol_changed = false;
		AudioObjectID vol_id = kAudioObjectUnknown;

		os_unfair_lock_lock(&g_state_lock);
		const bool ok = garnet_audio_set_mute(&g_core, slot, muted, now_ms, &vol_changed);
		if (ok) {
			vol_id = g_core.devices[slot].volume_object_id;
			publish_gain_locked(slot);
			arm_ddc_timer_locked(now_ms);
		}
		os_unfair_lock_unlock(&g_state_lock);
		if (!ok) {
			return kAudioHardwareBadObjectError;
		}

		notify_property_async(inObjectID, kAudioBooleanControlPropertyValue,
		                      kAudioObjectPropertyScopeGlobal);
		if (vol_changed && vol_id != kAudioObjectUnknown) {
			notify_property_async(vol_id, kAudioLevelControlPropertyScalarValue,
			                      kAudioObjectPropertyScopeGlobal);
			notify_property_async(vol_id, kAudioLevelControlPropertyDecibelValue,
			                      kAudioObjectPropertyScopeGlobal);
		}
		return kAudioHardwareNoError;
	}

	return kAudioHardwareUnknownPropertyError;
}

static OSStatus GarnetAudio_StartIO(AudioServerPlugInDriverRef inDriver,
                                    AudioObjectID inDeviceObjectID, UInt32 inClientID) {
	(void)inDriver;
	(void)inClientID;
	uint32_t slot = 0u;
	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	if (!garnet_audio_decode_object_id(inDeviceObjectID, &slot, &kind) ||
	    kind != GARNET_AUDIO_OBJ_DEVICE) {
		return kAudioHardwareBadObjectError;
	}

	struct garnet_audio_device_state snap;
	pthread_mutex_lock(&g_hda_lock);
	os_unfair_lock_lock(&g_state_lock);
	const struct garnet_audio_device_state *dev = garnet_audio_find_device_by_slot(&g_core, slot);
	const bool has_dev = (dev != NULL);
	if (has_dev) {
		snap = *dev;
		publish_gain_locked(slot);
	}
	os_unfair_lock_unlock(&g_state_lock);
	if (!has_dev) {
		pthread_mutex_unlock(&g_hda_lock);
		return kAudioHardwareBadObjectError;
	}
	bool started_first = false;
	if (g_io_client_counts[slot] == 0u) {
		quiesce_rt_slot(&g_rt_slots[slot]);
		atomic_store_explicit(&g_rt_slots[slot].sample_rate_hz, snap.nominal_sample_rate,
		                      memory_order_release);
		atomic_store_explicit(&g_rt_slots[slot].channels, snap.max_channels, memory_order_release);
		atomic_store_explicit(&g_rt_slots[slot].buffer_frames,
		                      garnet_hda_buffer_frames_for_channels(snap.max_channels),
		                      memory_order_release);
		atomic_store_explicit(&g_rt_slots[slot].hda_channels,
		                      garnet_hda_even_channels(snap.max_channels),
		                      memory_order_release);
		atomic_store_explicit(&g_rt_slots[slot].write_initialized, 0u, memory_order_release);
		g_rt_slots[slot].ramp_gain = rt_target_gain(&g_rt_slots[slot]);
		atomic_store_explicit(&g_rt_slots[slot].anchor_host_time, mach_absolute_time(),
		                      memory_order_release);
		atomic_fetch_add_explicit(&g_rt_slots[slot].timestamp_seed, 1u, memory_order_relaxed);
		if (!garnet_hda_connect() || !garnet_hda_start_slot(slot, &snap)) {
			pthread_mutex_unlock(&g_hda_lock);
			return kAudioHardwareNotRunningError;
		}
		atomic_store_explicit(&g_rt_slots[slot].io_running, 1u, memory_order_seq_cst);
		started_first = true;
	}
	g_io_client_counts[slot]++;
	pthread_mutex_unlock(&g_hda_lock);
	if (started_first) {
		notify_property_async(inDeviceObjectID, kAudioDevicePropertyDeviceIsRunning,
		                      kAudioObjectPropertyScopeGlobal);
	}
	return kAudioHardwareNoError;
}

static OSStatus GarnetAudio_StopIO(AudioServerPlugInDriverRef inDriver,
                                   AudioObjectID inDeviceObjectID, UInt32 inClientID) {
	(void)inDriver;
	(void)inClientID;
	uint32_t slot = 0u;
	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	if (!garnet_audio_decode_object_id(inDeviceObjectID, &slot, &kind) ||
	    kind != GARNET_AUDIO_OBJ_DEVICE) {
		return kAudioHardwareBadObjectError;
	}

	bool stopped_last = false;
	pthread_mutex_lock(&g_hda_lock);
	if (g_io_client_counts[slot] > 0u) {
		g_io_client_counts[slot]--;
		if (g_io_client_counts[slot] == 0u) {
			quiesce_rt_slot(&g_rt_slots[slot]);
			garnet_hda_stop_slot(slot);
			atomic_store_explicit(&g_rt_slots[slot].write_initialized, 0u, memory_order_release);
			stopped_last = true;
		}
	}
	pthread_mutex_unlock(&g_hda_lock);
	if (stopped_last) {
		notify_property_async(inDeviceObjectID, kAudioDevicePropertyDeviceIsRunning,
		                      kAudioObjectPropertyScopeGlobal);
	}
	return kAudioHardwareNoError;
}

/* Lock-free real-time clock anchor for CoreAudio HAL IO cycles. */
static OSStatus GarnetAudio_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver,
                                             AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                             Float64 *outSampleTime, UInt64 *outHostTime,
                                             UInt64 *outSeed) {
	(void)inDriver;
	(void)inClientID;
	if (outSampleTime == NULL || outHostTime == NULL || outSeed == NULL) {
		return kAudioHardwareIllegalOperationError;
	}

	uint32_t slot = 0u;
	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	if (!garnet_audio_decode_object_id(inDeviceObjectID, &slot, &kind) ||
	    kind != GARNET_AUDIO_OBJ_DEVICE) {
		return kAudioHardwareBadObjectError;
	}

	struct garnet_rt_slot *rt = &g_rt_slots[slot];
	atomic_fetch_add_explicit(&g_hda.in_flight, 1u, memory_order_acq_rel);
	if (atomic_load_explicit(&g_hda.ready, memory_order_acquire) != 0u &&
	    atomic_load_explicit(&rt->hda_active, memory_order_acquire) != 0u &&
	    g_hda.control != NULL) {
		struct garnet_hda_control_snapshot snapshot;
		if (garnet_hda_control_read(g_hda.control, &snapshot) &&
		    snapshot.zero_host_time != 0u && snapshot.generation != 0u) {
			*outSampleTime = (Float64)snapshot.zero_sample_time;
			*outHostTime = snapshot.zero_host_time;
			*outSeed = (UInt64)snapshot.generation;
			atomic_fetch_sub_explicit(&g_hda.in_flight, 1u, memory_order_release);
			return kAudioHardwareNoError;
		}
	}
	atomic_fetch_sub_explicit(&g_hda.in_flight, 1u, memory_order_release);

	const uint64_t now_ticks = mach_absolute_time();
	const uint64_t anchor =
	    atomic_load_explicit(&rt->anchor_host_time, memory_order_acquire);
	const uint32_t rate_hz =
	    atomic_load_explicit(&rt->sample_rate_hz, memory_order_acquire);
	const uint32_t ch =
	    atomic_load_explicit(&rt->channels, memory_order_acquire);
	const uint64_t seed =
	    atomic_load_explicit(&rt->timestamp_seed, memory_order_acquire);
	const uint32_t stored_frames =
	    atomic_load_explicit(&rt->buffer_frames, memory_order_acquire);
	const uint32_t fallback_frames =
	    stored_frames ? stored_frames : garnet_hda_buffer_frames_for_channels(ch ? ch : 2u);

	const double ticks_per_period =
	    host_ticks_per_second() * ((double)fallback_frames /
	                               (double)(rate_hz ? rate_hz : 48000u));
	const uint64_t elapsed = (now_ticks >= anchor) ? (now_ticks - anchor) : 0u;
	const uint64_t periods =
	    (ticks_per_period > 0.0) ? (uint64_t)((double)elapsed / ticks_per_period) : 0u;

	*outSampleTime = (Float64)(periods * (uint64_t)fallback_frames);
	*outHostTime = anchor + (uint64_t)((double)periods * ticks_per_period);
	*outSeed = seed;
	return kAudioHardwareNoError;
}

static OSStatus GarnetAudio_WillDoIOOperation(AudioServerPlugInDriverRef inDriver,
                                              AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                              UInt32 inOperationID, Boolean *outWillDo,
                                              Boolean *outWillDoInPlace) {
	(void)inDriver;
	(void)inDeviceObjectID;
	(void)inClientID;
	if (outWillDo == NULL || outWillDoInPlace == NULL) {
		return kAudioHardwareIllegalOperationError;
	}
	if (inOperationID == kAudioServerPlugInIOOperationWriteMix) {
		*outWillDo = true;
		*outWillDoInPlace = true;
	} else {
		*outWillDo = false;
		*outWillDoInPlace = true;
	}
	return kAudioHardwareNoError;
}

static OSStatus GarnetAudio_BeginIOOperation(AudioServerPlugInDriverRef inDriver,
                                             AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                             UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                             const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
	(void)inDriver;
	(void)inDeviceObjectID;
	(void)inClientID;
	(void)inOperationID;
	(void)inIOBufferFrameSize;
	(void)inIOCycleInfo;
	return kAudioHardwareNoError;
}

/* Strictly lock-free and allocation-free real-time PCM copy with software volume. */
static OSStatus GarnetAudio_DoIOOperation(AudioServerPlugInDriverRef inDriver,
                                          AudioObjectID inDeviceObjectID,
                                          AudioObjectID inStreamObjectID, UInt32 inClientID,
                                          UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                          const AudioServerPlugInIOCycleInfo *inIOCycleInfo,
                                          void *ioMainBuffer, void *ioSecondaryBuffer) {
	(void)inDriver;
	(void)inStreamObjectID;
	(void)inClientID;
	(void)ioSecondaryBuffer;

	if (inOperationID != kAudioServerPlugInIOOperationWriteMix || ioMainBuffer == NULL ||
	    inIOBufferFrameSize == 0u) {
		return kAudioHardwareNoError;
	}

	uint32_t slot = 0u;
	enum garnet_audio_obj_kind kind = GARNET_AUDIO_OBJ_NONE;
	if (!garnet_audio_decode_object_id(inDeviceObjectID, &slot, &kind) ||
	    kind != GARNET_AUDIO_OBJ_DEVICE) {
		return kAudioHardwareBadObjectError;
	}

	struct garnet_rt_slot *rt = &g_rt_slots[slot];
	atomic_fetch_add_explicit(&rt->rt_in_flight, 1u, memory_order_seq_cst);
	atomic_fetch_add_explicit(&g_hda.in_flight, 1u, memory_order_acq_rel);
	if (atomic_load_explicit(&rt->io_running, memory_order_seq_cst) != 0u &&
	    atomic_load_explicit(&rt->hda_active, memory_order_acquire) != 0u &&
	    atomic_load_explicit(&g_hda.ready, memory_order_acquire) != 0u &&
	    g_hda.pcm != NULL && inIOCycleInfo != NULL) {
		const uint32_t buffer_frames =
		    atomic_load_explicit(&rt->buffer_frames, memory_order_acquire);
		const uint32_t hda_channels =
		    atomic_load_explicit(&rt->hda_channels, memory_order_acquire);
		const uint32_t stream_channels =
		    atomic_load_explicit(&rt->channels, memory_order_acquire);
		const uint32_t rate_hz =
		    atomic_load_explicit(&rt->sample_rate_hz, memory_order_acquire);
		const Float64 sample_time = inIOCycleInfo->mOutputTime.mSampleTime;
		if (buffer_frames != 0u && hda_channels != 0u && stream_channels != 0u &&
		    isfinite(sample_time) && sample_time >= 0.0) {
			uint32_t frames = inIOBufferFrameSize;
			uint32_t skip = 0u;
			if (frames > buffer_frames) {
				skip = frames - buffer_frames;
				frames = buffer_frames;
			}
			const uint64_t sample = (uint64_t)sample_time + skip;
			if (atomic_load_explicit(&rt->write_initialized, memory_order_relaxed) != 0u) {
				const uint64_t expected =
				    atomic_load_explicit(&rt->next_write_sample, memory_order_relaxed);
				if (sample > expected) {
					const uint64_t gap = sample - expected;
					const uint32_t zero_frames =
					    (gap >= (uint64_t)buffer_frames) ? buffer_frames : (uint32_t)gap;
					(void)garnet_hda_zero_pcm(
					    g_hda.pcm, buffer_frames,
					    garnet_hda_ring_offset(expected, buffer_frames), zero_frames,
					    hda_channels);
				}
			}
			const uint32_t offset = garnet_hda_ring_offset(sample, buffer_frames);
			(void)garnet_hda_write_pcm_gain(g_hda.pcm, buffer_frames, offset,
			                                (const float *)ioMainBuffer +
			                                    (size_t)skip * stream_channels,
			                                frames, stream_channels, hda_channels,
			                                &rt->ramp_gain, rt_target_gain(rt),
			                                garnet_hda_volume_ramp_step(rate_hz));
			atomic_store_explicit(&rt->next_write_sample, sample + frames,
			                      memory_order_relaxed);
			atomic_store_explicit(&rt->write_initialized, 1u, memory_order_relaxed);
		}
	}
	atomic_fetch_sub_explicit(&g_hda.in_flight, 1u, memory_order_release);
	atomic_fetch_sub_explicit(&rt->rt_in_flight, 1u, memory_order_release);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	return kAudioHardwareNoError;
}

static OSStatus GarnetAudio_EndIOOperation(AudioServerPlugInDriverRef inDriver,
                                           AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                           UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                           const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
	(void)inDriver;
	(void)inDeviceObjectID;
	(void)inClientID;
	(void)inOperationID;
	(void)inIOBufferFrameSize;
	(void)inIOCycleInfo;
	return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface g_driver_interface = {
	._reserved = NULL,
	.QueryInterface = GarnetAudio_QueryInterface,
	.AddRef = GarnetAudio_AddRef,
	.Release = GarnetAudio_Release,
	.Initialize = GarnetAudio_Initialize,
	.CreateDevice = GarnetAudio_CreateDevice,
	.DestroyDevice = GarnetAudio_DestroyDevice,
	.AddDeviceClient = GarnetAudio_AddDeviceClient,
	.RemoveDeviceClient = GarnetAudio_RemoveDeviceClient,
	.PerformDeviceConfigurationChange = GarnetAudio_PerformDeviceConfigurationChange,
	.AbortDeviceConfigurationChange = GarnetAudio_AbortDeviceConfigurationChange,
	.HasProperty = GarnetAudio_HasProperty,
	.IsPropertySettable = GarnetAudio_IsPropertySettable,
	.GetPropertyDataSize = GarnetAudio_GetPropertyDataSize,
	.GetPropertyData = GarnetAudio_GetPropertyData,
	.SetPropertyData = GarnetAudio_SetPropertyData,
	.StartIO = GarnetAudio_StartIO,
	.StopIO = GarnetAudio_StopIO,
	.GetZeroTimeStamp = GarnetAudio_GetZeroTimeStamp,
	.WillDoIOOperation = GarnetAudio_WillDoIOOperation,
	.BeginIOOperation = GarnetAudio_BeginIOOperation,
	.DoIOOperation = GarnetAudio_DoIOOperation,
	.EndIOOperation = GarnetAudio_EndIOOperation,
};

__attribute__((visibility("default"))) void *
GarnetDisplayAudio_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
	(void)inAllocator;
	if (inRequestedTypeUUID == NULL ||
	    !CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
		return NULL;
	}
	atomic_fetch_add_explicit(&g_ref_count, 1u, memory_order_relaxed);
	return &g_driver_interface_ptr;
}

#endif /* __APPLE__ */
