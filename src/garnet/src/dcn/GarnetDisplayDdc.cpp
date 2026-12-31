// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// GarnetDisplayDdc.cpp: Zero-fbLock GarnetI2CInterface, GarnetDisplayParameterHandler,
// coalesced thread_call worker, Dekker S3/HPD/unload quiesce barrier, and lifecycle facade.

#include "GarnetDisplayDdc.hpp"
#include "dcn41_i2c_aux_xfer.hpp"
#include "dcn_hdr_refwhite.hpp"
#include "../amd/rdna4_log.h"
#if GARNET_BOOTKC_LATEBIND
#include "../syskc_latebind.hpp"
#endif

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

#define DDCLOG(fmt, ...) ::amdgpu::rdna4_logf("ddc: " fmt "\n", ##__VA_ARGS__)

namespace {

uint64_t ddc_now_ms() {
    uint64_t up = 0u;
    uint64_t ns = 0u;
    clock_get_uptime(&up);
    absolutetime_to_nanoseconds(up, &ns);
    return ns / 1000000ULL;
}

rdna4ddc::BootPolicy read_boot_policy() {
    uint32_t i2cVal = 1u;
    uint32_t ddcVal = 1u;
    uint32_t edmVal = 1u;
    uint32_t hdrSliderVal = 1u;
    const bool hasI2c = PE_parse_boot_argn("garnet-i2c", &i2cVal, sizeof(i2cVal));
    const bool hasDdc = PE_parse_boot_argn("garnet-ddc", &ddcVal, sizeof(ddcVal));
    const bool hasEdm = PE_parse_boot_argn("garnet-ddc-edm", &edmVal, sizeof(edmVal));
    const bool hasHdrSlider = PE_parse_boot_argn("garnet-hdr-slider", &hdrSliderVal, sizeof(hdrSliderVal));
    return rdna4ddc::compute_boot_policy(
        hasI2c, i2cVal, hasDdc, ddcVal, hasEdm, edmVal, hasHdrSlider, hdrSliderVal);
}

IOReturn xfer_status_to_ioreturn(rdna4ddc::XferStatus st) {
    switch (st) {
        case rdna4ddc::XferStatus::kOk:            return kIOReturnSuccess;
        case rdna4ddc::XferStatus::kBadArg:        return kIOReturnBadArgument;
        case rdna4ddc::XferStatus::kUnsupported:   return kIOReturnUnsupportedMode;
        case rdna4ddc::XferStatus::kDenied:        return kIOReturnNotPrivileged;
        case rdna4ddc::XferStatus::kNotReady:      return kIOReturnNotReady;
        case rdna4ddc::XferStatus::kDisconnected:  return kIOReturnNoDevice;
        case rdna4ddc::XferStatus::kBusy:          return kIOReturnBusy;
        case rdna4ddc::XferStatus::kPreempted:     return kIOReturnAborted;
        case rdna4ddc::XferStatus::kNack:          return kIOReturnNoDevice;
        case rdna4ddc::XferStatus::kTimeout:       return kIOReturnTimeout;
        case rdna4ddc::XferStatus::kAborted:       return kIOReturnAborted;
        case rdna4ddc::XferStatus::kOverflow:      return kIOReturnOverrun;
        case rdna4ddc::XferStatus::kWriteRefused:  return kIOReturnNotPermitted;
        case rdna4ddc::XferStatus::kBreakerOpen:   return kIOReturnNotResponding;
        case rdna4ddc::XferStatus::kVcpUnsupported:return kIOReturnUnsupported;
        case rdna4ddc::XferStatus::kBadChecksum:
        case rdna4ddc::XferStatus::kIoError:
        default:                                   return kIOReturnIOError;
    }
}

struct HeadSlot {
    IOLock *lock = nullptr;
    IOLock *ioLock = nullptr;
    rdna4ddc::QuiesceState quiesce {};
    rdna4ddc::DisplayDdcState ddc {};
    rdna4ddc::DdcCiPacing pacing {};
    rdna4dcn::DdcBusTarget bus {};
    rdna4ddc::BootPolicy policy {};
    uint64_t interfaceId = 0u;
    uint32_t paramsSignature = 0u;
    uint64_t nextProbeRetryMs = 0u;
    bool attached = false;
    bool paramsPublished = false;
    bool probePending = false;
    bool workerActive = false;
    bool dpmsBlanked = false;

    IOService *fb = nullptr;
    IOService *i2cIface = nullptr;
    IOService *display = nullptr;
    IOService *paramHandler = nullptr;
    thread_call_t workerCall = nullptr;
};

HeadSlot gHeads[rdna4ddc::kMaxHeads] {};

IOLock *ensure_head_lock(HeadSlot &h) {
    IOLock *lk = __atomic_load_n(&h.lock, __ATOMIC_ACQUIRE);
    if (lk) return lk;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&h.lock, &expected, fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}

IOLock *ensure_io_lock(HeadSlot &h) {
    IOLock *lk = __atomic_load_n(&h.ioLock, __ATOMIC_ACQUIRE);
    if (lk) return lk;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&h.ioLock, &expected, fresh, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}

// Caller holds ioLock. The pacing deadline is updated under lock after each DDC write.
bool wait_for_ddc_slot(HeadSlot &h) {
    for (;;) {
        uint64_t deadline = 0u;
        IOLockLock(h.lock);
        deadline = h.pacing.nextDdcAllowedMs;
        IOLockUnlock(h.lock);

        const uint64_t now = ddc_now_ms();
        if (now >= deadline) return true;
        if (h.quiesce.is_stopping()) return false;
        const uint64_t remaining = deadline - now;
        IOSleep(static_cast<uint32_t>(remaining > 10u ? 10u : remaining));
    }
}

void schedule_head_worker(HeadSlot &h, uint32_t delayMs) {
    if (!h.quiesce.enter_io()) return;
    thread_call_t call = __atomic_load_n(&h.workerCall, __ATOMIC_ACQUIRE);
    if (call) {
        if (delayMs == 0u) {
            (void)thread_call_enter(call);
        } else {
            uint64_t deadline = 0u;
            clock_interval_to_deadline(delayMs, kMillisecondScale, &deadline);
            (void)thread_call_enter_delayed(call, deadline);
        }
    }
    h.quiesce.leave_io();
}

// Dekker quiesce barrier: mark stopping, drain active callers/workers, cancel queued
// thread_call, and drain any callback that started concurrently before cancel.
void quiesce_head(HeadSlot &h) {
    (void)h.quiesce.begin_quiesce();
    thread_call_t call = __atomic_load_n(&h.workerCall, __ATOMIC_ACQUIRE);
    if (call) {
        (void)thread_call_cancel(call);
    }
    while (!h.quiesce.is_quiesced()) {
        IOSleep(1u);
    }
    if (call) {
        (void)thread_call_cancel(call);
        while (!h.quiesce.is_quiesced()) {
            IOSleep(1u);
        }
    }
}

const OSSymbol *display_key_parameters() {
#if GARNET_BOOTKC_LATEBIND
    return garnet_latebind::late_display_key(garnet_latebind::DisplayKeyId::kParameters);
#else
    return gIODisplayParametersKey;
#endif
}

const OSSymbol *display_key_brightness() {
#if GARNET_BOOTKC_LATEBIND
    return garnet_latebind::late_display_key(garnet_latebind::DisplayKeyId::kBrightness);
#else
    return gIODisplayBrightnessKey;
#endif
}

const OSSymbol *display_key_contrast() {
#if GARNET_BOOTKC_LATEBIND
    return garnet_latebind::late_display_key(garnet_latebind::DisplayKeyId::kContrast);
#else
    return gIODisplayContrastKey;
#endif
}

const OSSymbol *display_key_speaker_volume() {
#if GARNET_BOOTKC_LATEBIND
    return garnet_latebind::late_display_key(garnet_latebind::DisplayKeyId::kSpeakerVolume);
#else
    return gIODisplaySpeakerVolumeKey;
#endif
}

const OSSymbol *display_key_audio_mute() {
#if GARNET_BOOTKC_LATEBIND
    return garnet_latebind::late_display_key(garnet_latebind::DisplayKeyId::kAudioMute);
#else
    return gIODisplayAudioMuteAndScreenBlankKey;
#endif
}

const OSSymbol *display_key_commit() {
#if GARNET_BOOTKC_LATEBIND
    return garnet_latebind::late_display_key(garnet_latebind::DisplayKeyId::kParametersCommit);
#else
    return gIODisplayParametersCommitKey;
#endif
}

const OSSymbol *display_key_capability_string() {
#if GARNET_BOOTKC_LATEBIND
    return garnet_latebind::late_display_key(garnet_latebind::DisplayKeyId::kCapabilityString);
#else
    return gIODisplayCapabilityStringKey;
#endif
}

bool display_add_parameter(OSDictionary *dict, const OSSymbol *sym, SInt32 minVal, SInt32 maxVal) {
#if GARNET_BOOTKC_LATEBIND
    return garnet_latebind::late_display_add_parameter(dict, sym, minVal, maxVal);
#else
    return IODisplay::addParameter(dict, sym, minVal, maxVal);
#endif
}

bool display_set_parameter(OSDictionary *dict, const OSSymbol *sym, SInt32 val) {
#if GARNET_BOOTKC_LATEBIND
    return garnet_latebind::late_display_set_parameter(dict, sym, val);
#else
    return IODisplay::setParameter(dict, sym, val);
#endif
}

const OSSymbol *param_id_to_symbol(rdna4ddc::ParamId p) {
    switch (p) {
        case rdna4ddc::kParamBrightness:    return display_key_brightness();
        case rdna4ddc::kParamContrast:      return display_key_contrast();
        case rdna4ddc::kParamSpeakerVolume: return display_key_speaker_volume();
        case rdna4ddc::kParamAudioMute:     return display_key_audio_mute();
        default:                            return nullptr;
    }
}

bool is_managed_ddc_param_symbol(const OSSymbol *sym) {
    if (!sym) return false;
    if (sym == display_key_brightness() ||
        sym == display_key_contrast() ||
        sym == display_key_speaker_volume() ||
        sym == display_key_audio_mute() ||
        sym == display_key_commit()) {
        return true;
    }
    return rdna4ddc::is_managed_ddc_param_key(sym->getCStringNoCopy());
}

// Build a fresh private IODisplayParameters dictionary that preserves existing non-DDC
// entries (such as AppleDisplay bgsc/ggsc/rgsc/vblm/ownr) and creates fresh private
// sub-dictionaries for hardware-verified DDC/CI parameters without mutating the live dict.
OSDictionary *build_merged_params_dict(OSDictionary *existingDict,
                                       const rdna4ddc::VerifiedParamsSnapshot &snap) {
    if (!snap.hasAny) return nullptr;
    const unsigned int cap = (existingDict ? existingDict->getCount() : 0u) + 8u;
    OSDictionary *fresh = OSDictionary::withCapacity(cap);
    if (!fresh) return nullptr;

    auto preserveNonDdcExisting = [&]() -> bool {
        if (!existingDict) return true;
        OSCollectionIterator *it = OSCollectionIterator::withCollection(existingDict);
        if (!it) return false;
        bool copiedOk = false;
        for (uint32_t attempt = 0u; attempt < 3u; ++attempt) {
            if (attempt > 0u) {
                fresh->flushCollection();
                it->reset();
            }
            while (OSObject *keyObj = it->getNextObject()) {
                const OSSymbol *k = OSDynamicCast(OSSymbol, keyObj);
                if (!k || is_managed_ddc_param_symbol(k)) continue;
                if (OSObject *val = existingDict->getObject(k)) {
                    (void)fresh->setObject(k, val);
                }
            }
            if (it->isValid()) {
                copiedOk = true;
                break;
            }
        }
        it->release();
        return copiedOk;
    };

    auto setVerifiedParam = [&](const rdna4ddc::VerifiedParamEntry &e) -> bool {
        const OSSymbol *sym = param_id_to_symbol(e.param);
        if (!sym) return false;
        if (!display_add_parameter(fresh, sym, e.minValue, e.maxValue)) return false;
        (void)display_set_parameter(fresh, sym, e.value);
        return true;
    };

    auto setCommitParam = [&]() -> bool {
        const OSSymbol *commitKey = display_key_commit();
        if (!commitKey) return false;
        if (!display_add_parameter(fresh, commitKey, 0, 1)) return false;
        (void)display_set_parameter(fresh, commitKey, 0);
        return true;
    };

    if (!rdna4ddc::populate_merged_display_params(
            snap, preserveNonDdcExisting, setVerifiedParam, setCommitParam)) {
        fresh->release();
        return nullptr;
    }
    return fresh;
}

void remove_capability_tag(IOService *target) {
    if (!target) return;
    if (const OSSymbol *capKey = display_key_capability_string()) {
        target->removeProperty(capKey);
    } else {
        target->removeProperty("IODisplayCapabilityString");
    }
}

void strip_managed_ddc_params(IOService *target) {
    if (!target) return;
    const OSSymbol *paramsKey = display_key_parameters();
    if (!paramsKey) return;
    OSObject *existingObj = target->copyProperty(paramsKey);
    OSDictionary *existingDict = OSDynamicCast(OSDictionary, existingObj);
    if (!existingDict) {
        if (existingObj) existingObj->release();
        return;
    }

    const unsigned int cap = existingDict->getCount();
    OSDictionary *fresh = OSDictionary::withCapacity(cap > 0u ? cap : 1u);
    if (!fresh) {
        existingObj->release();
        return;
    }

    bool removedAny = false;
    bool copiedOk = false;
    if (OSCollectionIterator *it = OSCollectionIterator::withCollection(existingDict)) {
        for (uint32_t attempt = 0u; attempt < 3u; ++attempt) {
            if (attempt > 0u) {
                fresh->flushCollection();
                removedAny = false;
                it->reset();
            }
            while (OSObject *keyObj = it->getNextObject()) {
                const OSSymbol *k = OSDynamicCast(OSSymbol, keyObj);
                if (!k) continue;
                if (is_managed_ddc_param_symbol(k)) {
                    removedAny = true;
                    continue;
                }
                if (OSObject *val = existingDict->getObject(k)) {
                    (void)fresh->setObject(k, val);
                }
            }
            if (it->isValid()) {
                copiedOk = true;
                break;
            }
        }
        it->release();
    }

    if (copiedOk && removedAny) {
        (void)target->setProperty(paramsKey, fresh);
    }
    fresh->release();
    existingObj->release();
}

void publish_params_to_display(HeadSlot &h, bool includeCapabilityTag = true,
                               bool forceRepublish = false) {
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    IOService *disp = nullptr;
    rdna4ddc::VerifiedParamsSnapshot snap {};
    bool tagEdm = false;
    bool clearStaleEdm = false;

    IOLockLock(lk);
    if (h.display && h.policy.ddcParamHandlerEnabled) {
        snap = rdna4ddc::snapshot_verified_params(h.ddc);
        if (!snap.hasAny) {
            const bool wasPublished = h.paramsPublished;
            h.paramsPublished = false;
            h.paramsSignature = 0u;
            if (includeCapabilityTag || wasPublished) {
                disp = h.display;
                disp->retain();
                clearStaleEdm = true;
            }
        } else if (forceRepublish || !h.paramsPublished || snap.signature != h.paramsSignature) {
            disp = h.display;
            disp->retain();
            tagEdm = includeCapabilityTag && h.policy.edmCapabilityTag &&
                     snap.entries[rdna4ddc::kParamBrightness].supported;
            clearStaleEdm = includeCapabilityTag && !tagEdm;
        }
    }
    IOLockUnlock(lk);

    if (!disp) return;

    if (!snap.hasAny) {
        if (clearStaleEdm) {
            remove_capability_tag(disp);
            strip_managed_ddc_params(disp);
        }
        disp->release();
        return;
    }

    // Publish IODisplayCapabilityString as OSData BEFORE IODisplayParameters so
    // corebrightnessd's _DSIICDeviceNew -> _setEDMStatus reads a CFData payload
    // without a boot race (OSString causes CFDataGetBytePtr(NULL) crash).
    if (tagEdm) {
        static constexpr char kEdmCap[] = "(model(EDM))";
        if (OSData *edmData = OSData::withBytes(kEdmCap, sizeof(kEdmCap) - 1u)) {
            if (const OSSymbol *capKey = display_key_capability_string()) {
                disp->setProperty(capKey, edmData);
            } else {
                disp->setProperty("IODisplayCapabilityString", edmData);
            }
            edmData->release();
        }
    } else if (clearStaleEdm) {
        remove_capability_tag(disp);
    }

    const OSSymbol *paramsKey = display_key_parameters();
    OSObject *existingObj = paramsKey ? disp->copyProperty(paramsKey) : nullptr;
    OSDictionary *existingDict = OSDynamicCast(OSDictionary, existingObj);
    OSDictionary *fresh = build_merged_params_dict(existingDict, snap);
    if (existingObj) existingObj->release();

    if (fresh) {
        bool published = false;
        if (paramsKey) {
            published = disp->setProperty(paramsKey, fresh);
        }
        if (published) {
            IOLockLock(lk);
            if (h.display == disp) {
                h.paramsPublished = true;
                if (rdna4ddc::snapshot_verified_params(h.ddc).signature == snap.signature) {
                    h.paramsSignature = snap.signature;
                }
            }
            IOLockUnlock(lk);
        }
        fresh->release();
    }
    disp->release();
}

void sync_cached_param_to_display(HeadSlot &h, rdna4ddc::ParamId p, uint16_t) {
    if (!param_id_to_symbol(p)) return;
    publish_params_to_display(h, /*includeCapabilityTag=*/false);
}

bool run_hardware_probe(uint32_t headIndex, HeadSlot &h) {
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return false;

    const uint64_t entryMs = ddc_now_ms();
    IOLockLock(lk);
    const rdna4dcn::DdcBusTarget bus = h.bus;
    const bool breakerAllows = h.ddc.breaker.allows_io(entryMs);
    if (!breakerAllows && !h.quiesce.is_stopping()) {
        uint32_t retryDelayMs = 0u;
        const bool verifiedNow = h.ddc.has_any_verified_param();
        if (h.ddc.record_probe_outcome(verifiedNow, /*transientPreempt=*/true, entryMs, &retryDelayMs) &&
            h.attached && !h.dpmsBlanked && h.policy.ddcParamHandlerEnabled && !h.probePending) {
            h.probePending = true;
            h.nextProbeRetryMs = entryMs + retryDelayMs;
        }
    }
    IOLockUnlock(lk);

    if (!breakerAllows || h.quiesce.is_stopping()) return false;

    struct ProbeSpec {
        rdna4ddc::ParamId param;
        uint8_t vcp;
    };
    static constexpr ProbeSpec kContinuous[3] = {
        { rdna4ddc::kParamBrightness,    rdna4ddc::kVcpBrightness },
        { rdna4ddc::kParamContrast,      rdna4ddc::kVcpContrast },
        { rdna4ddc::kParamSpeakerVolume, rdna4ddc::kVcpSpeakerVolume },
    };

    bool sawTransient = false;
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (h.quiesce.is_stopping()) return false;
        if (kContinuous[i].param == rdna4ddc::kParamBrightness) {
            IOLockLock(lk);
            const bool skipLockedHdrBr = h.ddc.is_hdr_physical_brightness_gated();
            IOLockUnlock(lk);
            if (skipLockedHdrBr) continue;
        }
        rdna4ddc::VcpReply reply {};
        rdna4ddc::XferStatus st = rdna4dcn::ddc_get_vcp(bus, kContinuous[i].vcp, &reply);
        if (st == rdna4ddc::XferStatus::kBadChecksum && !h.quiesce.is_stopping()) {
            IOSleep(rdna4ddc::kSetVcpSettleMs);
            st = rdna4dcn::ddc_get_vcp(bus, kContinuous[i].vcp, &reply);
        }
        if (rdna4ddc::is_transient_probe_status(st)) {
            sawTransient = true;
            break;
        }
        const uint64_t nowMs = ddc_now_ms();
        IOLockLock(lk);
        if (st == rdna4ddc::XferStatus::kOk) {
            (void)h.ddc.apply_continuous_probe(kContinuous[i].param, reply, nowMs);
        } else if (st == rdna4ddc::XferStatus::kNack || st == rdna4ddc::XferStatus::kTimeout ||
                   st == rdna4ddc::XferStatus::kAborted) {
            h.ddc.breaker.record_failure(nowMs);
        }
        const bool stopNow = !h.ddc.breaker.allows_io(nowMs);
        IOLockUnlock(lk);
        if (stopNow) break;
    }

    if (!h.quiesce.is_stopping()) {
        rdna4ddc::VcpReply reply8D {};
        rdna4ddc::XferStatus st8D = rdna4ddc::XferStatus::kNotReady;
        if (!sawTransient) {
            st8D = rdna4dcn::ddc_get_vcp(bus, rdna4ddc::kVcpAudioMute, &reply8D);
            if (rdna4ddc::is_transient_probe_status(st8D)) {
                sawTransient = true;
            }
        }
        const uint64_t nowMs = ddc_now_ms();
        uint32_t retryDelayMs = 0u;
        bool retryScheduled = false;
        uint32_t retryAttempt = 0u;
        IOLockLock(lk);
        if (!sawTransient) {
            if (st8D == rdna4ddc::XferStatus::kOk) {
                (void)h.ddc.apply_mute_probe(reply8D, nowMs);
            } else {
                // Unsupported or missing VCP 0x8D falls back to VCP 0x62 = 0 only if 0x62 verified.
                rdna4ddc::VcpReply empty {};
                (void)h.ddc.apply_mute_probe(empty, nowMs);
            }
        }
        const bool verified = h.ddc.has_any_verified_param();
        const bool wantRetry = h.ddc.record_probe_outcome(verified, sawTransient, nowMs, &retryDelayMs);
        if (wantRetry && h.attached && !h.dpmsBlanked && !h.quiesce.is_stopping() &&
            h.policy.ddcParamHandlerEnabled && !h.probePending) {
            h.probePending = true;
            h.nextProbeRetryMs = nowMs + retryDelayMs;
            retryScheduled = true;
            retryAttempt = h.ddc.probeRetryCount;
        }
        const bool br = h.ddc.ch[rdna4ddc::kParamBrightness].supported;
        const bool ct = h.ddc.ch[rdna4ddc::kParamContrast].supported;
        const bool sv = h.ddc.ch[rdna4ddc::kParamSpeakerVolume].supported;
        const bool mt = h.ddc.ch[rdna4ddc::kParamAudioMute].supported;
        const bool fb62 = h.ddc.muteFallbackToVol62;
        IOLockUnlock(lk);

        if (verified && !sawTransient) {
            DDCLOG("head %u probe verified: brightness=%u contrast=%u volume=%u mute=%u(fb62=%u)",
                   headIndex, br ? 1u : 0u, ct ? 1u : 0u, sv ? 1u : 0u, mt ? 1u : 0u, fb62 ? 1u : 0u);
        } else if (retryScheduled) {
            DDCLOG("head %u probe deferred (preempt=%u, retry %u/%u in %u ms)",
                   headIndex, sawTransient ? 1u : 0u, retryAttempt, rdna4ddc::kProbeRetryMax, retryDelayMs);
        } else if (sawTransient) {
            DDCLOG("head %u probe interrupted (preempt=1, verified=%u)",
                   headIndex, verified ? 1u : 0u);
        } else {
            DDCLOG("head %u probe: no verified DDC/CI VCPs (fail-closed, zero params published)", headIndex);
        }
        return verified;
    }
    return false;
}

void ddc_worker_trampoline(thread_call_param_t p0, thread_call_param_t) {
    const uint32_t headIndex = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p0));
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    if (!h.quiesce.enter_io()) return;

    IOLock *lk = ensure_head_lock(h);
    if (!lk) {
        h.quiesce.leave_io();
        return;
    }

    // Serialize worker execution per head.
    IOLockLock(lk);
    if (h.workerActive) {
        IOLockUnlock(lk);
        h.quiesce.leave_io();
        return;
    }
    h.workerActive = true;
    IOLockUnlock(lk);

    for (;;) {
        bool doProbe = false;
        rdna4ddc::PendingWrite pw {};
        bool haveWrite = false;
        bool doSave = false;
        uint32_t rearmCommitMs = 0u;
        rdna4dcn::DdcBusTarget bus {};

        const uint64_t nowMs = ddc_now_ms();
        IOLockLock(lk);
        if (h.quiesce.is_stopping()) {
            h.workerActive = false;
            IOLockUnlock(lk);
            break;
        }
        bus = h.bus;
        if (h.probePending && (h.nextProbeRetryMs == 0u || nowMs >= h.nextProbeRetryMs)) {
            h.probePending = false;
            h.nextProbeRetryMs = 0u;
            doProbe = true;
        } else if (h.ddc.pop_next_pending_write(nowMs, &pw)) {
            haveWrite = true;
        } else if (h.ddc.should_send_save_now(nowMs)) {
            doSave = h.ddc.mark_save_sent(nowMs);
        } else {
            if (h.probePending && h.nextProbeRetryMs > nowMs && h.attached && !h.dpmsBlanked) {
                const uint64_t waitMs = h.nextProbeRetryMs - nowMs;
                rearmCommitMs = static_cast<uint32_t>(waitMs > 0xFFFFFFFFULL ? 0xFFFFFFFFu : waitMs);
            }
            if (h.ddc.commitPending && h.ddc.breaker.allows_io(nowMs)) {
                const uint64_t targetMs = h.ddc.lastCommitRequestMs + rdna4ddc::kSaveDebounceMs;
                if (targetMs > nowMs) {
                    const uint32_t commitWait = static_cast<uint32_t>(targetMs - nowMs);
                    if (rearmCommitMs == 0u || commitWait < rearmCommitMs) {
                        rearmCommitMs = commitWait;
                    }
                }
            }
            const uint64_t writeDueMs = h.ddc.next_write_retry_ms();
            if (writeDueMs > nowMs) {
                const uint32_t writeWait = static_cast<uint32_t>(writeDueMs - nowMs);
                if (rearmCommitMs == 0u || writeWait < rearmCommitMs) {
                    rearmCommitMs = writeWait;
                }
            }
            // Clear workerActive atomically with the empty-queue check to prevent lost wakeups.
            h.workerActive = false;
            IOLockUnlock(lk);
            if (rearmCommitMs > 0u && !h.quiesce.is_stopping()) {
                schedule_head_worker(h, rearmCommitMs);
            }
            break;
        }
        IOLockUnlock(lk);

        if (doProbe) {
            IOLock *io = ensure_io_lock(h);
            if (!io) {
                IOLockLock(lk);
                h.workerActive = false;
                IOLockUnlock(lk);
                break;
            }
            IOLockLock(io);
            const bool ready = wait_for_ddc_slot(h) && !h.quiesce.is_stopping();
            if (ready) {
                (void)run_hardware_probe(headIndex, h);
            }
            IOLockUnlock(io);
            if (ready && !h.quiesce.is_stopping()) {
                publish_params_to_display(h);
            }
            if (!ready) break;
            continue;
        }

        if (haveWrite) {
            IOLock *io = ensure_io_lock(h);
            if (!io) {
                IOLockLock(lk);
                h.workerActive = false;
                IOLockUnlock(lk);
                break;
            }
            IOLockLock(io);
            const bool ready = wait_for_ddc_slot(h) && !h.quiesce.is_stopping();
            bool needSyncDisplay = false;
            bool hdrLockedNow = false;
            uint32_t bridgeTargetNits = 0u;
            if (ready) {
                // macOS repeats its values at every display reconfiguration, and an HDR monitor can
                // shift its colours on a contrast write that changes nothing.
                rdna4ddc::XferStatus readStatus = rdna4ddc::XferStatus::kOk;
                auto confirmed = rdna4ddc::ConfirmResult::kWrite;
                if (pw.confirmFirst) {
                    rdna4ddc::VcpReply held {};
                    readStatus = rdna4dcn::ddc_get_vcp(bus, pw.vcp, &held);
                    confirmed = rdna4ddc::confirm_result(pw, readStatus, held);
                    if (confirmed == rdna4ddc::ConfirmResult::kWrite) {
                        IOSleep(rdna4ddc::kSetVcpSettleMs);
                    }
                }
                const bool alreadyHeld = confirmed == rdna4ddc::ConfirmResult::kAlreadyHeld;
                rdna4ddc::XferStatus st = rdna4ddc::XferStatus::kNotReady;
                if (alreadyHeld) {
                    st = rdna4ddc::XferStatus::kOk;
                } else if (confirmed == rdna4ddc::ConfirmResult::kWrite) {
                    st = rdna4dcn::ddc_set_vcp(bus, pw.vcp, pw.wireValue);
                }
                DDCLOG("head %u VCP 0x%02x = %u %s (status %u, read %u)", headIndex, pw.vcp, pw.wireValue,
                       alreadyHeld ? "already set, not written"
                       : confirmed == rdna4ddc::ConfirmResult::kWrite ? "written" : "unreadable, retry later",
                       static_cast<uint32_t>(st), static_cast<uint32_t>(readStatus));
                const uint64_t doneMs = ddc_now_ms();
                IOLockLock(lk);
                h.ddc.complete_write(pw, st, doneMs, &hdrLockedNow, &bridgeTargetNits,
                                     alreadyHeld);
                h.pacing.after_set_vcp(doneMs);
                const rdna4ddc::VerifiedParamsSnapshot snap =
                    rdna4ddc::snapshot_verified_params(h.ddc);
                needSyncDisplay = rdna4ddc::post_write_needs_display_sync(
                    h.display != nullptr, h.policy.ddcParamHandlerEnabled,
                    snap.hasAny, h.paramsPublished, h.paramsSignature, snap.signature);
                IOLockUnlock(lk);
            } else {
                // The worker is quiescing: keep the value for the next run instead of losing it.
                IOLockLock(lk);
                h.ddc.complete_write(pw, rdna4ddc::XferStatus::kNotReady, ddc_now_ms());
                IOLockUnlock(lk);
            }
            IOLockUnlock(io);
            if (hdrLockedNow) {
                rdna4dcn::hdrRefWhiteNoteSliderLocked(headIndex, true);
                DDCLOG("head %u HDR10 VCP 0x10 locked -> slider bridge=%s target=%u nits",
                       headIndex, bridgeTargetNits ? "active" : "disabled", bridgeTargetNits);
            }
            if (bridgeTargetNits != 0u && !h.quiesce.is_stopping()) {
                rdna4dcn::hdrRefWhiteApplyFromSlider(headIndex, bridgeTargetNits);
            }
            if (needSyncDisplay && !h.quiesce.is_stopping()) {
                publish_params_to_display(h, /*includeCapabilityTag=*/false);
            }
            if (!ready) break;
            continue;
        }

        if (doSave) {
            IOLock *io = ensure_io_lock(h);
            if (!io) {
                IOLockLock(lk);
                h.workerActive = false;
                IOLockUnlock(lk);
                break;
            }
            IOLockLock(io);
            const bool ready = wait_for_ddc_slot(h) && !h.quiesce.is_stopping();
            if (ready) {
                (void)rdna4dcn::ddc_save_settings(bus);
                const uint64_t doneMs = ddc_now_ms();
                IOLockLock(lk);
                h.pacing.after_save(doneMs);
                IOLockUnlock(lk);
            }
            IOLockUnlock(io);
            if (!ready) break;
            continue;
        }
    }

    IOLockLock(lk);
    h.workerActive = false;
    IOLockUnlock(lk);
    h.quiesce.leave_io();
}

IOReturn execute_i2c_request_for_head(uint32_t headIndex, IOI2CRequest *request, bool fromUserspace) {
    if (!request || headIndex >= rdna4ddc::kMaxHeads) return kIOReturnBadArgument;
    HeadSlot &h = gHeads[headIndex];
    if (!h.policy.i2cEnabled) {
        request->result = kIOReturnUnsupportedMode;
        return kIOReturnUnsupportedMode;
    }
    if (!h.quiesce.enter_io()) {
        request->result = kIOReturnNotReady;
        return kIOReturnNotReady;
    }

    IOLock *lk = ensure_head_lock(h);
    if (!lk) {
        h.quiesce.leave_io();
        request->result = kIOReturnNoMemory;
        return kIOReturnNoMemory;
    }

    const uint8_t sendAddr7 = rdna4ddc::normalize_i2c_addr7(request->sendAddress);
    const uint8_t replyAddr7 = rdna4ddc::normalize_i2c_addr7(request->replyAddress);
    const bool targetsDdcCi = (request->sendTransactionType != kIOI2CNoTransactionType &&
                               sendAddr7 == rdna4ddc::kDdcAddr7) ||
                              (request->replyTransactionType != kIOI2CNoTransactionType &&
                               replyAddr7 == rdna4ddc::kDdcAddr7);

    IOLock *io = nullptr;
    if (targetsDdcCi) {
        io = ensure_io_lock(h);
        if (!io) {
            h.quiesce.leave_io();
            request->result = kIOReturnNoMemory;
            return kIOReturnNoMemory;
        }
        IOLockLock(io);
    }

    const uint64_t nowMs = ddc_now_ms();
    IOLockLock(lk);
    const bool attached = h.attached;
    const rdna4dcn::DdcBusTarget bus = h.bus;
    const bool breakerBlocked = targetsDdcCi && !h.ddc.breaker.allows_io(nowMs);
    IOLockUnlock(lk);

    if (!attached) {
        if (io) IOLockUnlock(io);
        h.quiesce.leave_io();
        request->result = kIOReturnNotReady;
        return kIOReturnNotReady;
    }
    if (breakerBlocked) {
        request->result = kIOReturnNotResponding;
        request->sendBytes = 0u;
        request->replyBytes = 0u;
        if (io) IOLockUnlock(io);
        h.quiesce.leave_io();
        if (request->completion) request->completion(request);
        return kIOReturnSuccess;
    }

    uint64_t delayNs = 0u;
    if (request->minReplyDelay != 0u) {
        absolutetime_to_nanoseconds(request->minReplyDelay, &delayNs);
    }
    uint32_t delayMs = static_cast<uint32_t>(delayNs / 1000000ULL);
    if (delayNs > 0u && delayMs == 0u) delayMs = 1u;

    rdna4ddc::TransportReq xreq {};
    xreq.sendType = request->sendTransactionType;
    xreq.replyType = request->replyTransactionType;
    xreq.commFlags = request->commFlags;
    xreq.sendAddress = request->sendAddress;
    xreq.replyAddress = request->replyAddress;
    xreq.sendSubAddress = request->sendSubAddress;
    xreq.replySubAddress = request->replySubAddress;
    xreq.minReplyDelayMs = rdna4ddc::clamp_reply_delay_ms(delayMs);
    xreq.sendBuf = reinterpret_cast<const uint8_t *>(request->sendBuffer);
    xreq.sendBytes = request->sendBytes;
    xreq.replyBuf = reinterpret_cast<uint8_t *>(request->replyBuffer);
    xreq.replyBytes = request->replyBytes;
    xreq.fromUserspace = fromUserspace;

    if (io && !wait_for_ddc_slot(h)) {
        request->result = kIOReturnNotReady;
        request->sendBytes = 0u;
        request->replyBytes = 0u;
        IOLockUnlock(io);
        h.quiesce.leave_io();
        if (request->completion) request->completion(request);
        return kIOReturnNotReady;
    }

    uint8_t ddcCommand = 0u;
    const bool haveDdcCommand =
        rdna4ddc::decode_ddc_ci_command(xreq.sendBuf, xreq.sendBytes, &ddcCommand);
    const rdna4ddc::TransportResult xres = rdna4dcn::ddc_execute_xfer(bus, xreq);
    request->sendBytes = xres.sendBytesDone;
    request->replyBytes = xres.replyBytesDone;
    request->result = xfer_status_to_ioreturn(xres.status);

    const uint64_t doneMs = ddc_now_ms();
    if (targetsDdcCi) {
        rdna4ddc::ParamId syncedParam = rdna4ddc::kParamCount;
        uint16_t syncedVal = 0u;
        bool needSync = false;

        IOLockLock(lk);
        if (xres.status == rdna4ddc::XferStatus::kOk) {
            h.ddc.breaker.record_success();
            if (xreq.sendType != rdna4ddc::kTxnNone && sendAddr7 == rdna4ddc::kDdcAddr7) {
                uint8_t vcp = 0u;
                uint16_t val = 0u;
                if (rdna4ddc::decode_set_vcp_snoop(xreq.sendBuf, xreq.sendBytes, &vcp, &val)) {
                    if (h.ddc.apply_external_set_vcp(vcp, val, doneMs, &syncedParam)) {
                        syncedVal = h.ddc.ch[syncedParam].cachedValue;
                        needSync = true;
                    }
                }
            }
        } else if (xres.status == rdna4ddc::XferStatus::kNack ||
                   xres.status == rdna4ddc::XferStatus::kTimeout ||
                   xres.status == rdna4ddc::XferStatus::kAborted) {
            h.ddc.breaker.record_failure(doneMs);
        }
        if (haveDdcCommand && ddcCommand == rdna4ddc::kCmdSetVcp) {
            h.pacing.after_set_vcp(doneMs);
        } else if (haveDdcCommand && ddcCommand == rdna4ddc::kCmdSaveSettings) {
            h.pacing.after_save(doneMs);
        }
        IOLockUnlock(lk);
        IOLockUnlock(io);

        if (needSync) {
            sync_cached_param_to_display(h, syncedParam, syncedVal);
        }
    }

    h.quiesce.leave_io();
    if (request->completion) {
        request->completion(request);
    }
    return kIOReturnSuccess;
}

bool param_handler_set_display(uint32_t headIndex, IOService *display) {
    if (!display || headIndex >= rdna4ddc::kMaxHeads) return false;
    HeadSlot &h = gHeads[headIndex];
    if (!h.policy.ddcParamHandlerEnabled) return false;

    IOLock *lk = ensure_head_lock(h);
    if (!lk) return false;

    bool haveVerified = false;
    IOService *oldDisp = nullptr;
    IOLockLock(lk);
    if (h.display != display) {
        oldDisp = h.display;
        h.display = display;
        h.display->retain();
        h.paramsPublished = false;
        h.paramsSignature = 0u;
    }
    haveVerified = h.ddc.has_any_verified_param();
    if (!haveVerified) {
        h.ddc.reset_probe_retries();
        h.probePending = true;
        h.nextProbeRetryMs = 0u;
    }
    IOLockUnlock(lk);

    if (oldDisp) oldDisp->release();

    if (haveVerified) {
        publish_params_to_display(h);
    } else {
        schedule_head_worker(h, 0u);
    }
    return true;
}

bool param_handler_do_integer_set(uint32_t headIndex, OSDictionary *params,
                                  const OSSymbol *paramName, uint32_t value) {
    if (!paramName || headIndex >= rdna4ddc::kMaxHeads) return false;
    HeadSlot &h = gHeads[headIndex];
    if (!h.policy.ddcParamHandlerEnabled || h.quiesce.is_stopping()) return false;

    IOLock *lk = ensure_head_lock(h);
    if (!lk) return false;

    const uint64_t nowMs = ddc_now_ms();
    const OSSymbol *commitKey = display_key_commit();
    if (commitKey && paramName == commitKey) {
        IOLockLock(lk);
        const bool ok = h.ddc.request_commit(nowMs);
        IOLockUnlock(lk);
        if (ok) {
            schedule_head_worker(h, rdna4ddc::kSaveDebounceMs);
        }
        return ok;
    }

    rdna4ddc::ParamId pid = rdna4ddc::kParamCount;
    if (paramName == display_key_brightness()) pid = rdna4ddc::kParamBrightness;
    else if (paramName == display_key_contrast()) pid = rdna4ddc::kParamContrast;
    else if (paramName == display_key_speaker_volume()) pid = rdna4ddc::kParamSpeakerVolume;
    else if (paramName == display_key_audio_mute()) pid = rdna4ddc::kParamAudioMute;
    else return false;

    IOService *disp = nullptr;
    uint16_t clamped = 0u;
    uint32_t newSig = 0u;
    bool wasPublished = false;
    bool secondaryParamChanged = false;
    bool bridgedHdrSlider = false;
    uint32_t sliderTargetNits = 0u;
    IOLockLock(lk);
    const uint16_t prevMuteVal = h.ddc.ch[rdna4ddc::kParamAudioMute].cachedValue;
    bool accepted = false;
    if (pid == rdna4ddc::kParamBrightness && h.ddc.is_hdr_slider_bridged()) {
        accepted = h.ddc.request_set_hdr_slider(value, &clamped, &sliderTargetNits);
        bridgedHdrSlider = accepted;
    } else {
        accepted = h.ddc.request_set_param(pid, value, nowMs, &clamped);
    }
    if (accepted) {
        newSig = rdna4ddc::snapshot_verified_params(h.ddc).signature;
        wasPublished = h.paramsPublished;
        secondaryParamChanged =
            (pid != rdna4ddc::kParamAudioMute) &&
            (h.ddc.ch[rdna4ddc::kParamAudioMute].cachedValue != prevMuteVal);
        if (h.display) {
            disp = h.display;
            disp->retain();
        }
    }
    IOLockUnlock(lk);

    if (!accepted) return false;

    bool liveParamsMatched = false;
    if (disp) {
        if (const OSSymbol *paramsKey = display_key_parameters()) {
            if (OSObject *liveObj = disp->copyProperty(paramsKey)) {
                liveParamsMatched = (params != nullptr && liveObj == params);
                liveObj->release();
            }
        }
        disp->release();
    }

    const bool updatedInPlace =
        params && display_set_parameter(params, paramName, static_cast<SInt32>(clamped));
    if (!rdna4ddc::do_integer_set_needs_republish(updatedInPlace, liveParamsMatched,
                                                  wasPublished, secondaryParamChanged)) {
        IOLockLock(lk);
        if (h.paramsPublished && rdna4ddc::snapshot_verified_params(h.ddc).signature == newSig) {
            h.paramsSignature = newSig;
        }
        IOLockUnlock(lk);
    } else {
        publish_params_to_display(h, /*includeCapabilityTag=*/false, /*forceRepublish=*/true);
    }
    if (bridgedHdrSlider) {
        rdna4dcn::hdrRefWhiteApplyFromSlider(headIndex, sliderTargetNits);
    } else {
        schedule_head_worker(h, 0u);
    }
    return true;
}

bool param_handler_do_data_set(uint32_t, const OSSymbol *, OSData *) {
    return false;
}

bool param_handler_do_update(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads) return false;
    HeadSlot &h = gHeads[headIndex];
    if (!h.policy.ddcParamHandlerEnabled || h.quiesce.is_stopping()) return false;

    IOLock *lk = ensure_head_lock(h);
    if (!lk) return false;

    const uint64_t nowMs = ddc_now_ms();
    bool needRefresh = false;
    IOLockLock(lk);
    if (h.attached && !h.dpmsBlanked && h.ddc.should_probe_on_update(nowMs)) {
        needRefresh = true;
        h.probePending = true;
        h.nextProbeRetryMs = 0u;
    }
    IOLockUnlock(lk);

    if (needRefresh) {
        schedule_head_worker(h, 0u);
    }
    return true;
}

void param_handler_stop_head(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    quiesce_head(h);
    IOService *disp = nullptr;
    if (IOLock *lk = ensure_head_lock(h)) {
        IOLockLock(lk);
        disp = h.display;
        h.display = nullptr;
        h.paramsPublished = false;
        h.paramsSignature = 0u;
        IOLockUnlock(lk);
    }
    if (disp) disp->release();
}

}  // namespace

#if !GARNET_BOOTKC_LATEBIND
// ---- GarnetI2CInterface ------------------------------------------------------------------------

OSDefineMetaClassAndStructors(GarnetI2CInterface, IOI2CInterface)

GarnetI2CInterface *GarnetI2CInterface::withHead(uint32_t headIndex, uint64_t interfaceId, bool isDp) {
    if (headIndex >= rdna4ddc::kMaxHeads) return nullptr;
    auto *obj = new GarnetI2CInterface;
    if (!obj) return nullptr;
    if (!obj->init()) {
        obj->release();
        return nullptr;
    }
    obj->fHeadIndex = headIndex;
    obj->fIsDp = isDp;
    obj->fID = interfaceId;
    obj->setProperty(kIOI2CBusTypeKey,
                     static_cast<unsigned long long>(isDp ? kIOI2CBusTypeDisplayPort : kIOI2CBusTypeI2C),
                     32u);
    obj->setProperty(kIOI2CTransactionTypesKey,
                     static_cast<unsigned long long>(isDp ? 0x1Fu : 0x0Fu), 32u);
    obj->setProperty(kIOI2CSupportedCommFlagsKey,
                     static_cast<unsigned long long>(kIOI2CUseSubAddressCommFlag), 32u);
    return obj;
}

IOReturn GarnetI2CInterface::startIO(IOI2CRequest *request) {
    return execute_i2c_request_for_head(fHeadIndex, request, /*fromUserspace=*/true);
}

void GarnetI2CInterface::stop(IOService *provider) {
    if (fHeadIndex < rdna4ddc::kMaxHeads) {
        quiesce_head(gHeads[fHeadIndex]);
    }
    IOI2CInterface::stop(provider);
}

// ---- GarnetDisplayParameterHandler -------------------------------------------------------------

OSDefineMetaClassAndStructors(GarnetDisplayParameterHandler, IODisplayParameterHandler)

GarnetDisplayParameterHandler *GarnetDisplayParameterHandler::withHead(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads) return nullptr;
    auto *obj = new GarnetDisplayParameterHandler;
    if (!obj) return nullptr;
    if (!obj->init()) {
        obj->release();
        return nullptr;
    }
    obj->fHeadIndex = headIndex;
    return obj;
}

bool GarnetDisplayParameterHandler::setDisplay(IODisplay *display) {
    return param_handler_set_display(fHeadIndex, display);
}

bool GarnetDisplayParameterHandler::doIntegerSet(OSDictionary *params, const OSSymbol *paramName,
                                                 UInt32 value) {
    return param_handler_do_integer_set(fHeadIndex, params, paramName, value);
}

bool GarnetDisplayParameterHandler::doDataSet(const OSSymbol *paramName, OSData *value) {
    return param_handler_do_data_set(fHeadIndex, paramName, value);
}

bool GarnetDisplayParameterHandler::doUpdate(void) {
    return param_handler_do_update(fHeadIndex);
}

void GarnetDisplayParameterHandler::stop(IOService *provider) {
    param_handler_stop_head(fHeadIndex);
    IODisplayParameterHandler::stop(provider);
}
#endif  // !GARNET_BOOTKC_LATEBIND

IOReturn garnet_ddc_late_i2c_start_io(uint32_t headIndex, IOI2CRequest *request) {
    return execute_i2c_request_for_head(headIndex, request, /*fromUserspace=*/true);
}

void garnet_ddc_late_i2c_stop(uint32_t headIndex) {
    if (headIndex < rdna4ddc::kMaxHeads) {
        quiesce_head(gHeads[headIndex]);
    }
}

bool garnet_ddc_late_param_set_display(uint32_t headIndex, IOService *display) {
    return param_handler_set_display(headIndex, display);
}

bool garnet_ddc_late_param_do_integer_set(uint32_t headIndex, OSDictionary *params,
                                          const OSSymbol *paramName, uint32_t value) {
    return param_handler_do_integer_set(headIndex, params, paramName, value);
}

bool garnet_ddc_late_param_do_data_set(uint32_t headIndex, const OSSymbol *paramName,
                                       OSData *value) {
    return param_handler_do_data_set(headIndex, paramName, value);
}

bool garnet_ddc_late_param_do_update(uint32_t headIndex) {
    return param_handler_do_update(headIndex);
}

void garnet_ddc_late_param_stop(uint32_t headIndex) {
    param_handler_stop_head(headIndex);
}

// ---- Lifecycle Facade --------------------------------------------------------------------------

bool garnet_ddc_attach_display(IOService *fb, const GarnetDdcHeadConfig &cfg) {
    if (!fb || cfg.headIndex >= rdna4ddc::kMaxHeads) return false;

    rdna4dcn::ddc_transport_init();
    const rdna4ddc::BootPolicy policy = read_boot_policy();
    const bool ddcDisabled = !(policy.i2cEnabled && policy.ddcParamHandlerEnabled);
    (void)fb->setProperty("Garnet,DdcDisabled",
                          static_cast<uint64_t>(ddcDisabled ? 1u : 0u), 32u);
    if (!policy.i2cEnabled) {
        DDCLOG("head %u disabled by boot-arg garnet-i2c=0", cfg.headIndex);
        return false;
    }

    garnet_ddc_detach_display(cfg.headIndex);
    // A new sink starts awake, whatever the previous one on this connector left behind.
    if (cfg.isDp) rdna4dcn::ddc_aux_set_dpms_blanked(cfg.auxInst, false);

    HeadSlot &h = gHeads[cfg.headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return false;

    uint64_t ifaceId = cfg.interfaceId;
    if (ifaceId == 0u) {
        const uint64_t regId = fb->getRegistryEntryID();
        ifaceId = (regId != 0u) ? ((regId << 4) | (cfg.headIndex & 0xFu))
                                : (0x47524E5400000001ULL + cfg.headIndex);
    }

    thread_call_t call = thread_call_allocate(
        &ddc_worker_trampoline,
        reinterpret_cast<thread_call_param_t>(static_cast<uintptr_t>(cfg.headIndex)));
    if (!call) return false;

    IOLockLock(lk);
    h.bus.isDp = cfg.isDp;
    h.bus.ddcLine = cfg.ddcLine;
    h.bus.auxInst = cfg.auxInst;
    h.bus.hpdInst = cfg.hpdInst;
    h.bus.mstActive = cfg.mstActive;
    h.policy = policy;
    h.interfaceId = ifaceId;
    h.ddc.reset_for_disconnect();
    h.ddc.hdrSliderBridgeEnabled = policy.hdrSliderEnabled;
    h.ddc.hdrSliderBridgeForce = policy.hdrSliderForce;
    (void)h.ddc.sync_hdr_refwhite_slider(rdna4dcn::hdrRefWhiteEffectiveNits(cfg.headIndex),
                                         rdna4dcn::hdrRefWhiteSliderMaxNits(cfg.headIndex));
    h.pacing = {};
    h.ddc.set_hdr10_active(cfg.hdr10Active);
    h.paramsPublished = false;
    h.dpmsBlanked = false;
    h.probePending = policy.ddcParamHandlerEnabled;
    h.nextProbeRetryMs = 0u;
    h.fb = fb;
    h.fb->retain();
    __atomic_store_n(&h.workerCall, call, __ATOMIC_RELEASE);
    h.attached = true;
    IOLockUnlock(lk);
    h.quiesce.rearm();

    // Attach zero-fbLock GarnetI2CInterface and publish IOFBI2CInterfaceIDs (omitting IOFBI2CInterfaceInfo).
#if GARNET_BOOTKC_LATEBIND
    IOService *i2c = garnet_latebind::create_late_i2c_interface(cfg.headIndex, ifaceId, cfg.isDp);
    if (i2c) {
        if (i2c->attach(fb)) {
            (void)garnet_latebind::register_late_i2c_interface(i2c, ifaceId);
            if (OSArray *ids = OSArray::withCapacity(1u)) {
                if (OSNumber *num = OSNumber::withNumber(ifaceId, 64u)) {
                    ids->setObject(num);
                    num->release();
                    fb->setProperty(kIOFBI2CInterfaceIDsKey, ids);
                }
                ids->release();
            }
            IOLockLock(lk);
            h.i2cIface = i2c;
            IOLockUnlock(lk);
        } else {
            i2c->release();
        }
    }
#else
    GarnetI2CInterface *i2c = GarnetI2CInterface::withHead(cfg.headIndex, ifaceId, cfg.isDp);
    if (i2c) {
        if (i2c->attach(fb)) {
            (void)i2c->registerI2C(ifaceId);
            if (OSArray *ids = OSArray::withCapacity(1u)) {
                if (OSNumber *num = OSNumber::withNumber(ifaceId, 64u)) {
                    ids->setObject(num);
                    num->release();
                    fb->setProperty(kIOFBI2CInterfaceIDsKey, ids);
                }
                ids->release();
            }
            IOLockLock(lk);
            h.i2cIface = i2c;
            IOLockUnlock(lk);
        } else {
            i2c->release();
        }
    }
#endif

    // Attach GarnetDisplayParameterHandler unless disabled by garnet-ddc=0.
    if (policy.ddcParamHandlerEnabled) {
#if GARNET_BOOTKC_LATEBIND
        IOService *handler = garnet_latebind::create_late_display_param_handler(cfg.headIndex);
#else
        GarnetDisplayParameterHandler *handler = GarnetDisplayParameterHandler::withHead(cfg.headIndex);
#endif
        if (handler) {
            if (handler->attach(fb)) {
                handler->registerService();
                IOLockLock(lk);
                h.paramHandler = handler;
                IOLockUnlock(lk);
            } else {
                handler->release();
            }
        }
    }

    if (policy.ddcParamHandlerEnabled) {
        schedule_head_worker(h, 0u);
    }

    DDCLOG("head %u attached (%s %s=%u id=%#llx nativeParams=%u edm=%u hdrSlider=%s)",
           cfg.headIndex, cfg.isDp ? "DP" : "HDMI",
           cfg.isDp ? "aux" : "ddc",
           cfg.isDp ? static_cast<unsigned>(cfg.auxInst) : static_cast<unsigned>(cfg.ddcLine),
           static_cast<unsigned long long>(ifaceId),
           policy.ddcParamHandlerEnabled ? 1u : 0u,
           policy.edmCapabilityTag ? 1u : 0u,
           !policy.hdrSliderEnabled ? "off" : (policy.hdrSliderForce ? "force" : "auto"));
    return true;
}

void garnet_ddc_detach_display(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    quiesce_head(h);

    IOService *fb = nullptr;
    IOService *i2c = nullptr;
    IOService *disp = nullptr;
    IOService *handler = nullptr;
    thread_call_t call = nullptr;

    IOLockLock(lk);
    h.attached = false;
    h.dpmsBlanked = false;
    h.probePending = false;
    h.nextProbeRetryMs = 0u;
    h.paramsPublished = false;
    h.paramsSignature = 0u;
    h.ddc.reset_for_disconnect();
    fb = h.fb;                h.fb = nullptr;
    i2c = h.i2cIface;         h.i2cIface = nullptr;
    disp = h.display;         h.display = nullptr;
    handler = h.paramHandler; h.paramHandler = nullptr;
    call = __atomic_exchange_n(&h.workerCall, nullptr, __ATOMIC_ACQ_REL);
    IOLockUnlock(lk);

    if (call) {
        (void)thread_call_cancel(call);
        (void)thread_call_free(call);
    }
    if (handler) {
        (void)handler->terminate(kIOServiceRequired | kIOServiceSynchronous);
        if (fb && handler->getProvider() == fb) handler->detach(fb);
        handler->release();
    }
    if (i2c) {
        if (fb) {
            fb->removeProperty(kIOFBI2CInterfaceIDsKey);
        }
        (void)i2c->terminate(kIOServiceRequired | kIOServiceSynchronous);
        if (fb && i2c->getProvider() == fb) {
            i2c->detach(fb);
        }
        i2c->release();
    }
    if (disp) {
        remove_capability_tag(disp);
        strip_managed_ddc_params(disp);
        disp->release();
    }
    if (fb) fb->release();
}

void garnet_ddc_on_hpd(uint32_t headIndex, bool connected, const GarnetDdcHeadConfig *updatedCfg) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    if (!connected) {
        quiesce_head(h);
        IOService *disp = nullptr;
        IOLockLock(lk);
        h.ddc.reset_for_disconnect();
        h.paramsPublished = false;
        h.paramsSignature = 0u;
        h.probePending = false;
        h.nextProbeRetryMs = 0u;
        if (h.display) {
            disp = h.display;
            disp->retain();
        }
        IOLockUnlock(lk);
        rdna4dcn::hdrRefWhiteNoteSliderLocked(headIndex, false);
        if (disp) {
            remove_capability_tag(disp);
            strip_managed_ddc_params(disp);
            disp->release();
        }
        return;
    }

    const uint64_t nowMs = ddc_now_ms();
    IOLockLock(lk);
    const bool attached = h.attached;
    const bool rearm = attached && !h.dpmsBlanked;
    if (attached) {
        if (updatedCfg) {
            h.bus.isDp = updatedCfg->isDp;
            h.bus.ddcLine = updatedCfg->ddcLine;
            h.bus.auxInst = updatedCfg->auxInst;
            h.bus.hpdInst = updatedCfg->hpdInst;
            h.bus.mstActive = updatedCfg->mstActive;
            h.ddc.set_hdr10_active(updatedCfg->hdr10Active);
        }
        if (rearm) {
            h.ddc.on_hpd_reconnect_or_wake();
            h.probePending = h.policy.ddcParamHandlerEnabled;
            h.nextProbeRetryMs = h.probePending ? (nowMs + rdna4ddc::kPostWakeSettleMs) : 0u;
        }
    }
    IOLockUnlock(lk);

    if (rearm) {
        h.quiesce.rearm();
        if (h.policy.ddcParamHandlerEnabled) {
            schedule_head_worker(h, rdna4ddc::kPostWakeSettleMs);
        }
    }
}

void garnet_ddc_on_s3_suspend(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    quiesce_head(h);
}

void garnet_ddc_on_s3_resume(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    const uint64_t nowMs = ddc_now_ms();
    IOLockLock(lk);
    const bool attached = h.attached;
    const bool rearm = attached && !h.dpmsBlanked;
    const bool wantProbe = rearm && h.policy.ddcParamHandlerEnabled;
    if (rearm) {
        h.ddc.on_hpd_reconnect_or_wake();
        if (wantProbe) {
            h.probePending = true;
            h.nextProbeRetryMs = nowMs + rdna4ddc::kPostWakeSettleMs;
        }
    }
    IOLockUnlock(lk);

    if (rearm) {
        rdna4dcn::hdrRefWhiteNoteSliderLocked(headIndex, false);
        h.quiesce.rearm();
        if (wantProbe) {
            schedule_head_worker(h, rdna4ddc::kPostWakeSettleMs);
        }
    }
}

void garnet_ddc_on_dpms(uint32_t headIndex, bool blanked) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    if (blanked) {
        IOLockLock(lk);
        h.dpmsBlanked = true;
        h.probePending = false;
        h.nextProbeRetryMs = 0u;
        IOLockUnlock(lk);
        quiesce_head(h);
        return;
    }

    const uint64_t nowMs = ddc_now_ms();
    IOLockLock(lk);
    h.dpmsBlanked = false;
    const bool rearm = h.attached;
    const bool wantProbe = rearm && h.policy.ddcParamHandlerEnabled;
    if (rearm) {
        h.ddc.on_hpd_reconnect_or_wake();
        if (wantProbe) {
            h.probePending = true;
            h.nextProbeRetryMs = nowMs + rdna4ddc::kPostWakeSettleMs;
        }
    }
    IOLockUnlock(lk);

    if (rearm) {
        rdna4dcn::hdrRefWhiteNoteSliderLocked(headIndex, false);
        h.quiesce.rearm();
        if (wantProbe) schedule_head_worker(h, rdna4ddc::kPostWakeSettleMs);
    }
}

void garnet_ddc_on_modeset_complete(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    if (h.quiesce.is_stopping()) return;
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    const uint64_t nowMs = ddc_now_ms();
    bool wantProbe = false;
    IOLockLock(lk);
    if (h.attached && !h.dpmsBlanked && !h.quiesce.is_stopping() &&
        h.policy.ddcParamHandlerEnabled && !h.ddc.has_any_verified_param()) {
        h.ddc.on_hpd_reconnect_or_wake();
        h.probePending = true;
        h.nextProbeRetryMs = nowMs + rdna4ddc::kPostWakeSettleMs;
        wantProbe = true;
    }
    IOLockUnlock(lk);

    if (wantProbe) {
        schedule_head_worker(h, rdna4ddc::kPostWakeSettleMs);
    }
}

void garnet_ddc_set_hdr_active(uint32_t headIndex, bool hdr10Active) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    const uint64_t nowMs = ddc_now_ms();
    const uint32_t effNits = rdna4dcn::hdrRefWhiteEffectiveNits(headIndex);
    const uint32_t sliderMax = rdna4dcn::hdrRefWhiteSliderMaxNits(headIndex);
    bool wantProbe = false;
    bool wasBridged = false;
    bool nowBridged = false;
    IOLockLock(lk);
    wasBridged = h.ddc.is_hdr_slider_bridged();
    const bool exitedHdr = h.ddc.set_hdr10_active(hdr10Active);
    if (hdr10Active) {
        nowBridged = h.ddc.sync_hdr_refwhite_slider(effNits, sliderMax);
    }
    if (exitedHdr && h.attached && !h.dpmsBlanked && !h.quiesce.is_stopping() &&
        h.policy.ddcParamHandlerEnabled) {
        h.probePending = true;
        h.nextProbeRetryMs = nowMs + rdna4ddc::kPostWakeSettleMs;
        wantProbe = true;
    }
    IOLockUnlock(lk);

    if (!hdr10Active) {
        rdna4dcn::hdrRefWhiteNoteSliderLocked(headIndex, false);
    }
    if ((wasBridged || nowBridged) && !h.quiesce.is_stopping()) {
        publish_params_to_display(h, /*includeCapabilityTag=*/false,
                                  /*forceRepublish=*/(wasBridged != nowBridged));
    }
    if (wantProbe) {
        schedule_head_worker(h, rdna4ddc::kPostWakeSettleMs);
    }
}

void garnet_ddc_sync_hdr_refwhite(uint32_t headIndex, uint32_t effNits, uint32_t sliderMaxNits) {
    if (headIndex >= rdna4ddc::kMaxHeads) return;
    HeadSlot &h = gHeads[headIndex];
    IOLock *lk = ensure_head_lock(h);
    if (!lk) return;

    bool bridged = false;
    IOLockLock(lk);
    bridged = h.ddc.sync_hdr_refwhite_slider(effNits, sliderMaxNits);
    IOLockUnlock(lk);

    if (bridged && !h.quiesce.is_stopping()) {
        publish_params_to_display(h, /*includeCapabilityTag=*/false);
    }
}

IOReturn garnet_ddc_do_i2c_request(uint32_t headIndex, IOI2CRequest *request) {
    return execute_i2c_request_for_head(headIndex, request, /*fromUserspace=*/false);
}
