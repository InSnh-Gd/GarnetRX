// dcn_audio.cpp: Kernel runtime wrapper for DCN 4.01 DP/HDMI display audio.
#include "dcn_audio.h"
#include "../amd/rdna4_log.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <string.h>

namespace rdna4dcn {

namespace {

constexpr uint32_t kMaxAudioNotifySlots = 8u;

IOLock *gAudioNotifyLock = nullptr;
thread_call_t gAudioNotifyCall = nullptr;
IOService *gAudioNotifyPending[kMaxAudioNotifySlots] {};
volatile uint32_t gAudioNotifyInFlight = 0u;
rdna4audio::WallDtoClients gWallDtoClients {}; // guarded by gAudioNotifyLock

IOLock *ensure_audio_notify_lock() {
	IOLock *lk = __atomic_load_n(&gAudioNotifyLock, __ATOMIC_ACQUIRE);
	if (lk) return lk;
	IOLock *fresh = IOLockAlloc();
	if (!fresh) return nullptr;
	IOLock *expected = nullptr;
	if (__atomic_compare_exchange_n(&gAudioNotifyLock, &expected, fresh, false,
	                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return fresh;
	}
	IOLockFree(fresh);
	return expected;
}

void audio_notify_cb(thread_call_param_t, thread_call_param_t) {
	__atomic_fetch_add(&gAudioNotifyInFlight, 1u, __ATOMIC_SEQ_CST);
	IOLock *lk = __atomic_load_n(&gAudioNotifyLock, __ATOMIC_ACQUIRE);
	if (lk) {
		for (;;) {
			IOService *batch[kMaxAudioNotifySlots] {};
			uint32_t count = 0u;
			IOLockLock(lk);
			for (uint32_t i = 0u; i < kMaxAudioNotifySlots; ++i) {
				if (gAudioNotifyPending[i]) {
					batch[count++] = gAudioNotifyPending[i];
					gAudioNotifyPending[i] = nullptr;
				}
			}
			IOLockUnlock(lk);
			if (count == 0u) break;
			// Deliver kIOMessageServicePropertyChange strictly outside fFbLock.
			for (uint32_t i = 0u; i < count; ++i) {
				(void)batch[i]->messageClients(kIOMessageServicePropertyChange);
				batch[i]->release();
			}
		}
	}
	__atomic_fetch_sub(&gAudioNotifyInFlight, 1u, __ATOMIC_SEQ_CST);
}

thread_call_t ensure_audio_notify_call() {
	thread_call_t call = __atomic_load_n(&gAudioNotifyCall, __ATOMIC_ACQUIRE);
	if (call) return call;
	thread_call_t fresh = thread_call_allocate(&audio_notify_cb, nullptr);
	if (!fresh) return nullptr;
	thread_call_t expected = nullptr;
	if (__atomic_compare_exchange_n(&gAudioNotifyCall, &expected, fresh, false,
	                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return fresh;
	}
	(void)thread_call_free(fresh);
	return expected;
}

void audio_queue_property_notify(IOService *fb) {
	if (!fb) return;
	IOLock *lk = ensure_audio_notify_lock();
	thread_call_t call = ensure_audio_notify_call();
	if (!lk || !call) return;

	bool queued = false;
	IOLockLock(lk);
	for (uint32_t i = 0u; i < kMaxAudioNotifySlots; ++i) {
		if (gAudioNotifyPending[i] == fb) {
			queued = true;
			break;
		}
	}
	if (!queued) {
		for (uint32_t i = 0u; i < kMaxAudioNotifySlots; ++i) {
			if (!gAudioNotifyPending[i]) {
				fb->retain();
				gAudioNotifyPending[i] = fb;
				queued = true;
				break;
			}
		}
	}
	IOLockUnlock(lk);

	if (queued) {
		(void)thread_call_enter(call);
	}
}

void wall_dto_start(const AudioRuntimeState &st, const rdna4aux::ActiveOutput &out,
                    uint64_t pixelClockHz) {
	IOLock *lk = ensure_audio_notify_lock();
	if (!lk) return;
	IOLockLock(lk);
	rdna4audio::wallDtoAdd(gWallDtoClients, &st, out, pixelClockHz);
	IOLockUnlock(lk);
}

void wall_dto_stop(const AudioRuntimeState &st, const rdna4audio::AudioHw &hw) {
	IOLock *lk = ensure_audio_notify_lock();
	if (!lk) return;
	IOLockLock(lk);
	rdna4audio::wallDtoRemove(gWallDtoClients, &st);
	const rdna4audio::WallDtoClients playing = gWallDtoClients;
	IOLockUnlock(lk);
	if (hw.wrSeg1 && !rdna4audio::wallDtoRetarget(hw, playing)) {
		::amdgpu::rdna4_logf("dcn-audio: wall clock could not follow the remaining display");
	}
}

uint64_t build_port_id(const rdna4aux::ActiveOutput &out, uint32_t endpoint) {
	return (static_cast<uint64_t>(out.isDp ? 1u : 0u) << 32) |
	       (static_cast<uint64_t>(out.otg & 0xffu) << 24) |
	       (static_cast<uint64_t>(out.dig & 0xffu) << 16) |
	       (static_cast<uint64_t>(out.link & 0xffu) << 8) |
	       static_cast<uint64_t>(endpoint & 0xffu);
}

}  // namespace

void audioCancelPropertyNotify(IOService *fb) {
	if (!fb) return;
	if (IOLock *lk = __atomic_load_n(&gAudioNotifyLock, __ATOMIC_ACQUIRE)) {
		IOService *dropped = nullptr;
		IOLockLock(lk);
		for (uint32_t i = 0u; i < kMaxAudioNotifySlots; ++i) {
			if (gAudioNotifyPending[i] == fb) {
				dropped = gAudioNotifyPending[i];
				gAudioNotifyPending[i] = nullptr;
				break;
			}
		}
		IOLockUnlock(lk);
		if (dropped) dropped->release();
	}
	for (uint32_t i = 0u; i < 500u; ++i) {
		if (__atomic_load_n(&gAudioNotifyInFlight, __ATOMIC_SEQ_CST) == 0u) break;
		IOSleep(1u);
	}
}

void audioPublishProperties(IOService *fb, const AudioRuntimeState &st) {
	if (!fb) return;
	fb->setProperty("Garnet,AudioState", st.stateText);
	fb->setProperty("Garnet,AudioEndpoint", static_cast<unsigned long long>(st.endpoint), 32u);
	fb->setProperty("Garnet,AudioChannelsMax",
	                static_cast<unsigned long long>(st.caps.maxChannels), 32u);

	char rateBuf[96] {};
	rdna4audio::formatSampleRates(st.caps.lpcmRateMask, rateBuf, sizeof(rateBuf));
	fb->setProperty("Garnet,AudioRatesHz", rateBuf);

	if (st.eld.valid && st.eld.length > 0u) {
		if (OSData *eldData = OSData::withBytes(st.eld.bytes,
		                                        static_cast<unsigned int>(st.eld.length))) {
			fb->setProperty("Garnet,AudioEld", eldData);
			eldData->release();
		}
	} else {
		fb->removeProperty("Garnet,AudioEld");
	}

	if (strcmp(st.stateText, "inactive (stop)") != 0 &&
	    strcmp(st.stateText, "inactive (s5-shutdown)") != 0) {
		audio_queue_property_notify(fb);
	}
}

void audioRefreshCapabilities(IOService *fb, AudioRuntimeState &st,
                              const uint8_t *edid, size_t edidLen,
                              const rdna4aux::ActiveOutput &out) {
	const rdna4audio::EldPacket prevEld = st.eld;
	(void)rdna4audio::parseEdidAudioCaps(edid, edidLen, &st.caps);
	st.endpoint = rdna4audio::selectEndpointForOutput(out);
	st.dig = out.found ? out.dig : 0u;
	if (st.caps.audioSupported) {
		const uint8_t connType = out.isDp ? 1u : 0u;
		(void)rdna4audio::buildEld(st.caps, connType, build_port_id(out, st.endpoint), &st.eld);
	} else {
		st.eld = {};
	}
	if (prevEld.valid != st.eld.valid || prevEld.length != st.eld.length ||
	    (st.eld.length > 0u && memcmp(prevEld.bytes, st.eld.bytes, st.eld.length) != 0)) {
		st.liveKey.active = false;
	}

	if (!st.active) {
		if (!st.gateEnabled) {
			snprintf(st.stateText, sizeof(st.stateText),
			         "off (garnet-audio=0; sink=%s sads=%u ch=%u)",
			         st.caps.audioSupported ? "audio" : "none",
			         static_cast<unsigned>(st.caps.sadCount),
			         static_cast<unsigned>(st.caps.maxChannels));
		} else if (!st.caps.audioSupported) {
			strlcpy(st.stateText, "unsupported (no EDID audio)", sizeof(st.stateText));
		} else {
			snprintf(st.stateText, sizeof(st.stateText),
			         "ready (EP%u DIG%u sads=%u ch=%u)",
			         st.endpoint, st.dig,
			         static_cast<unsigned>(st.caps.sadCount),
			         static_cast<unsigned>(st.caps.maxChannels));
		}
	}
	audioPublishProperties(fb, st);
}

bool audioApply(IOService *fb, AudioRuntimeState &st,
                const rdna4audio::AudioHw &hw, const rdna4aux::ActiveOutput &out,
                uint64_t pixelClockHz, uint8_t dpLinkRateCode,
                const rdna4audio::AudioConfig *overrideCfg) {
	if (!st.gateEnabled) {
		audioPublishProperties(fb, st);
		return false;
	}
	if (!out.found || !st.caps.audioSupported) {
		st.active = false;
		st.liveKey = {};
		strlcpy(st.stateText, "unsupported", sizeof(st.stateText));
		audioPublishProperties(fb, st);
		return false;
	}

	rdna4audio::AudioConfig savedCfg {};
	const rdna4audio::AudioConfig *effectiveCfg = overrideCfg;
	if (!effectiveCfg && st.hasOverride) {
		const uint8_t rateBit = rdna4audio::rateBitForHz(st.overrideRateHz);
		if (rateBit != 0u && (st.caps.lpcmRateMask & rateBit) != 0u &&
		    st.overrideChannels >= 2u && st.overrideChannels <= st.caps.maxChannels) {
			savedCfg.sampleRateHz = st.overrideRateHz;
			savedCfg.channels = st.overrideChannels;
			savedCfg.bitsPerSample = 16u;
			savedCfg.speakerAlloc = st.caps.speakerAlloc ? st.caps.speakerAlloc : 0x01u;
			savedCfg.endpoint = rdna4audio::selectEndpointForOutput(out);
			effectiveCfg = &savedCfg;
		} else {
			st.hasOverride = false;
		}
	}

	pixelClockHz = rdna4audio::liveAudioPixelClockHz(hw, out, pixelClockHz);
	const rdna4audio::AudioConfig resolvedCfg =
	    rdna4audio::resolveEffectiveAudioConfig(out, st.caps, effectiveCfg);
	// Skip live hardware reprogramming when the exact same audio configuration is
	// already active; rewriting DCCG DTO / Azalia / HDMI ACR mid-stream causes
	// HDMI sinks to blank briefly while re-locking A/V.
	if (rdna4audio::liveAudioMatches(st.liveKey, out, resolvedCfg, pixelClockHz,
	                                 dpLinkRateCode, hw.wrAzaliaSeg2 != nullptr)) {
		if (!rdna4audio::wallDtoMatches(hw, out, pixelClockHz)) {
			(void)rdna4audio::programWallDto(hw, out, pixelClockHz);
		}
		if (overrideCfg) {
			st.hasOverride = true;
			st.overrideRateHz = overrideCfg->sampleRateHz;
			st.overrideChannels = overrideCfg->channels;
		}
		return true;
	}

	const rdna4audio::ProgramResult r =
	    rdna4audio::configureDisplayAudio(hw, out, st.caps, pixelClockHz,
	                                      dpLinkRateCode, effectiveCfg);
	if (!r.ok) {
		wall_dto_stop(st, hw);
		st.active = false;
		st.liveKey = {};
		snprintf(st.stateText, sizeof(st.stateText),
		         "error (DIG%u EP%u)", out.dig, rdna4audio::selectEndpointForOutput(out));
		audioPublishProperties(fb, st);
		return false;
	}

	if (overrideCfg) {
		st.hasOverride = true;
		st.overrideRateHz = overrideCfg->sampleRateHz;
		st.overrideChannels = overrideCfg->channels;
	}
	wall_dto_start(st, out, pixelClockHz);
	st.active = true;
	st.azaliaProgrammed = r.azaliaProgrammed;
	st.endpoint = r.endpoint;
	st.dig = r.dig;
	st.sampleRateHz = r.sampleRateHz;
	st.acrN = r.acrN;
	st.acrCts = r.acrCts;
	st.dpAudN = r.dpAudN;
	st.liveKey = {
		/*active=*/true,
		/*azaliaProgrammed=*/r.azaliaProgrammed,
		/*isDp=*/out.isDp,
		/*isHpo=*/out.isHpo,
		/*dig=*/out.dig,
		/*hpoStreamEnc=*/out.hpoStreamEnc,
		/*endpoint=*/resolvedCfg.endpoint,
		/*sampleRateHz=*/resolvedCfg.sampleRateHz,
		/*channels=*/resolvedCfg.channels,
		/*bitsPerSample=*/resolvedCfg.bitsPerSample,
		/*speakerAlloc=*/resolvedCfg.speakerAlloc,
		/*dpLinkRateCode=*/dpLinkRateCode,
		/*pixelClockHz=*/pixelClockHz,
	};

	const uint32_t activeChannels = effectiveCfg ? effectiveCfg->channels
	                                             : st.caps.maxChannels;
	if (out.isDp) {
		snprintf(st.stateText, sizeof(st.stateText),
		         "active (DP DIG%u EP%u %uHz %uch N=0x%x eld=%zuB)",
		         r.dig, r.endpoint, r.sampleRateHz,
		         static_cast<unsigned>(activeChannels), r.dpAudN, st.eld.length);
	} else {
		snprintf(st.stateText, sizeof(st.stateText),
		         "active (HDMI DIG%u EP%u %uHz %uch N=%u CTS=%u eld=%zuB)",
		         r.dig, r.endpoint, r.sampleRateHz,
		         static_cast<unsigned>(activeChannels), r.acrN, r.acrCts, st.eld.length);
	}
	::amdgpu::rdna4_logf("dcn-audio: display audio %s (azalia=%u)",
	                     st.stateText, r.azaliaProgrammed ? 1u : 0u);
	audioPublishProperties(fb, st);
	return true;
}

void audioTeardown(IOService *fb, AudioRuntimeState &st,
                   const rdna4audio::AudioHw &hw, const rdna4aux::ActiveOutput &out,
                   const char *reason) {
	const bool wasActive = st.active;
	if (wasActive && out.found) {
		(void)rdna4audio::disableDisplayAudio(hw, out, st.endpoint);
		::amdgpu::rdna4_logf("dcn-audio: display audio disabled (%s, DIG%u EP%u)",
		                     reason ? reason : "teardown", st.dig, st.endpoint);
	}
	wall_dto_stop(st, hw);
	st.active = false;
	st.azaliaProgrammed = false;
	st.liveKey = {};
	if (!st.gateEnabled) {
		snprintf(st.stateText, sizeof(st.stateText), "off (garnet-audio=0)");
	} else {
		snprintf(st.stateText, sizeof(st.stateText), "inactive (%s)",
		         reason ? reason : "teardown");
	}
	audioPublishProperties(fb, st);
}

}  // namespace rdna4dcn
