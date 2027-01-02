// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// SMU 14.0.x power management extensions: refcounted GFXOFF guard with
// delayed-idle hysteresis, sleep/wake quarantine events, activity-driven
// GFXCLK idle-DPM governor, power states, and PMFW metrics decoding.

#include "amdgpu_smu.h"

#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>

#ifdef KERNEL
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#endif

#include "amdgpu_log.h"
#ifdef KERNEL
#include "garnet_trace_ring.hpp"
#endif

namespace amdgpu {

namespace {

uint64_t power_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

// ---- Active GFXOFF guard state ----
const DeviceContext *gGfxOffDev         = nullptr;
SMUContext          *gGfxOffSmu         = nullptr;
GfxOffTelemetryFn    gGfxOffTelemFn     = nullptr;
void                *gGfxOffTelemCtx    = nullptr;
GfxOffTelemetryFn    gGfxOffTransFn     = nullptr;
void                *gGfxOffTransCtx    = nullptr;
GfxOffBusyFn         gGfxOffBusyFn      = nullptr;
void                *gGfxOffBusyCtx     = nullptr;
GfxOffPreAllowFn     gGfxOffPreAllowFn  = nullptr;
void                *gGfxOffPreAllowCtx = nullptr;

struct GfxOffNotify {
    GfxOffTelemetryFn fn      = nullptr;
    void             *ctx     = nullptr;
    GfxOffTelemetryFn transFn = nullptr;
    void             *transCtx = nullptr;
    GfxOffTelemetry   snap {};
};

GfxOffTelemetry gfxoff_make_telemetry_locked(const SMUContext &smu) {
    GfxOffTelemetry t {};
    t.hwEnabled        = smu.gfxoff.hw_enabled;
    t.hwDisallowed     = smu.gfxoff.hw_disallowed;
    t.faulted          = smu.gfxoff.faulted;
    t.lateDisabled     = smu.gfxoff.late_disabled;
    t.pendingAllow     = smu.gfxoff.pending_allow;
    t.disallowCount    = smu.gfxoff.disallow_count;
    t.disallowOps      = smu.gfxoff.disallow_ops;
    t.allowOps         = smu.gfxoff.allow_ops;
    t.idleTimerArms    = smu.gfxoff.idle_timer_arms;
    t.idleTimerCancels = smu.gfxoff.idle_timer_cancels;
    t.underflowCount   = smu.gfxoff.underflow_count;
    t.faultCount       = smu.gfxoff.fault_count;
    t.lateAllowCount   = smu.gfxoff.late_allow_count;
    t.maxAllowUs       = smu.gfxoff.max_allow_us;
    t.disabledReason   = smu.gfxoff.disabled_reason();
    return t;
}

void gfxoff_stage_notify_locked(const SMUContext &smu, GfxOffNotify *out) {
    if (!out || !gGfxOffTelemFn) return;
    out->fn   = gGfxOffTelemFn;
    out->ctx  = gGfxOffTelemCtx;
    out->snap = gfxoff_make_telemetry_locked(smu);
}

void gfxoff_stage_transition_locked(const SMUContext &smu, GfxOffNotify *out) {
    if (!out || !gGfxOffTransFn) return;
    out->transFn  = gGfxOffTransFn;
    out->transCtx = gGfxOffTransCtx;
    out->snap     = gfxoff_make_telemetry_locked(smu);
}

void gfxoff_flush_notify(const GfxOffNotify &n) {
    if (n.fn) n.fn(n.ctx, n.snap);
    if (n.transFn && (n.transFn != n.fn || n.transCtx != n.ctx)) {
        n.transFn(n.transCtx, n.snap);
    }
}

void gfxoff_sync_timer(SMUContext &smu);

kern_return_t gfxoff_send_allow_locked(const DeviceContext &dev, SMUContext &smu, GfxOffNotify *notify) {
    const uint64_t t0Ns = power_now_ns();
    const kern_return_t kr = smu_send_msg(dev, PPSMC::AllowGfxOff);
    const uint64_t t1Ns = power_now_ns();
    const uint64_t elapsedUs = (t1Ns >= t0Ns) ? ((t1Ns - t0Ns) / 1000ull) : 0ull;

    smu.gfxoff.commit(rdna4gfxoff::Action::SendAllow, kr == kIOReturnSuccess);
    gfxoff_sync_dev_state_locked(dev, smu);
#ifdef KERNEL
    trace_ring_emit(RDNA4N_TRACE_EV_GFXOFF, 0u, 0u, 0u, 0ull, 1ull, elapsedUs, kr == kIOReturnSuccess ? 1u : 0u);
#endif

    const uint32_t prevLate        = smu.gfxoff.late_allow_count;
    const bool     wasLateDisabled = smu.gfxoff.late_disabled;
    const rdna4gfxoff::Action breakerAct = smu.gfxoff.note_allow_latency_us(elapsedUs);
    if (breakerAct == rdna4gfxoff::Action::SendDisallow) {
        if (!wasLateDisabled) {
            SMU_LOG("gfxoff: disabling for this boot after %u slow AllowGfxOff replies (>%llu us, max=%llu us)",
                    smu.gfxoff.late_allow_count,
                    static_cast<unsigned long long>(rdna4gfxoff::kGfxOffLateThreshUs),
                    static_cast<unsigned long long>(smu.gfxoff.max_allow_us));
        }
        if (dev.smuOnline) {
            const kern_return_t dkr = smu_send_msg(dev, PPSMC::DisallowGfxOff);
            smu.gfxoff.finish_disable(dkr == kIOReturnSuccess);
        } else {
            smu.gfxoff.finish_disable(false);
        }
        gfxoff_sync_dev_state_locked(dev, smu);
    }
    if (smu.gfxoff.late_allow_count != prevLate || smu.gfxoff.late_disabled != wasLateDisabled) {
        gfxoff_stage_notify_locked(smu, notify);
    }
    gfxoff_stage_transition_locked(smu, notify);
    return kr;
}

kern_return_t gfxoff_try_idle_allow_locked(const DeviceContext &dev, SMUContext &smu,
                                           uint64_t now, GfxOffNotify *notify,
                                           uint32_t *rearmMsOut) {
    if (rearmMsOut) *rearmMsOut = 0u;
    const rdna4gfxoff::Action act = smu.gfxoff.on_idle_timer(dev.smuOnline, now);
    if (act == rdna4gfxoff::Action::SendAllow) {
        if (rdna4gfxoff::gfxoff_fast_try_close_for_allow(&dev.gfxoffFastState)) {
            return gfxoff_send_allow_locked(dev, smu, notify);
        }
        // A lock-free fast-path reader is active or ran since Phase 1: keep GC awake,
        // re-open FAST_OPEN, and defer AllowGfxOff by one hysteresis window.
        smu.gfxoff.pending_allow = true;
        smu.gfxoff.allow_deadline =
            now + static_cast<uint64_t>(rdna4gfxoff::kGfxOffIdleDelayMs) * 1000000ull;
        gfxoff_sync_dev_state_locked(dev, smu);
        if (rearmMsOut) *rearmMsOut = rdna4gfxoff::kGfxOffIdleDelayMs;
        return kIOReturnSuccess;
    }
    if (rearmMsOut) {
        *rearmMsOut = smu.gfxoff.pending_allow_rearm_ms(dev.smuOnline, now);
    }
    return kIOReturnSuccess;
}

#ifdef KERNEL
IOLock *volatile    gGfxOffTimerLock = nullptr;
IOWorkLoop         *gGfxOffWL        = nullptr;
IOTimerEventSource *gGfxOffTimer     = nullptr;
thread_t volatile   gGfxOffCbThread  = nullptr;

IOLock *gfxoff_timer_lock() {
    IOLock *cur = __atomic_load_n(&gGfxOffTimerLock, __ATOMIC_ACQUIRE);
    if (cur) return cur;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    if (OSCompareAndSwapPtr(nullptr, fresh, reinterpret_cast<void *volatile *>(&gGfxOffTimerLock))) {
        return fresh;
    }
    IOLockFree(fresh);
    return __atomic_load_n(&gGfxOffTimerLock, __ATOMIC_ACQUIRE);
}

void gfxoff_idle_timer_cb(OSObject *, IOTimerEventSource *sender) {
    GfxOffBusyFn     busyFn      = nullptr;
    void            *busyCtx     = nullptr;
    GfxOffPreAllowFn preAllowFn  = nullptr;
    void            *preAllowCtx = nullptr;
    bool             fastActive  = false;
    {
        SmuSeq seq;
        if (!seq.held) return;
        if (!gGfxOffDev || !gGfxOffSmu) return;
        if (!gGfxOffDev->smuOnline || gGfxOffDev->graphicsPowerQuarantined() ||
            gGfxOffSmu->sleepPending || gGfxOffSmu->wakeUnverified) {
            gGfxOffSmu->gfxoff.pending_allow = false;
            return;
        }
        if (gGfxOffSmu->gfxoff.hw_enabled && !gGfxOffSmu->gfxoff.faulted &&
            !gGfxOffSmu->gfxoff.late_disabled && gGfxOffSmu->gfxoff.pending_allow &&
            gGfxOffSmu->gfxoff.disallow_count == 0u &&
            rdna4gfxoff::gfxoff_fast_consume_activity_or_busy(&gGfxOffDev->gfxoffFastState)) {
            gGfxOffSmu->gfxoff.allow_deadline =
                power_now_ns() + static_cast<uint64_t>(rdna4gfxoff::kGfxOffIdleDelayMs) * 1000000ull;
            fastActive = true;
        } else {
            busyFn      = gGfxOffBusyFn;
            busyCtx     = gGfxOffBusyCtx;
            preAllowFn  = gGfxOffPreAllowFn;
            preAllowCtx = gGfxOffPreAllowCtx;
        }
    }
    if (fastActive) {
        if (sender) (void)sender->setTimeoutMS(rdna4gfxoff::kGfxOffIdleDelayMs);
        return;
    }

    // Check active rings/UMQs and unmap idle dynamic MES GFX queues strictly outside
    // SmuSeq; mark callback thread so nested gfx_off_ctrl skips gGfxOffTimerLock.
    __atomic_store_n(&gGfxOffCbThread, current_thread(), __ATOMIC_RELEASE);
    const bool busy = (busyFn != nullptr && busyFn(busyCtx)) ||
                      (preAllowFn != nullptr && !preAllowFn(preAllowCtx));
    __atomic_store_n(&gGfxOffCbThread, nullptr, __ATOMIC_RELEASE);

    if (busy) {
        bool rearm = false;
        {
            SmuSeq seq;
            if (seq.held && gGfxOffDev && gGfxOffSmu &&
                gGfxOffDev->smuOnline && !gGfxOffDev->graphicsPowerQuarantined() &&
                !gGfxOffSmu->sleepPending && !gGfxOffSmu->wakeUnverified &&
                gGfxOffSmu->gfxoff.hw_enabled && !gGfxOffSmu->gfxoff.faulted &&
                !gGfxOffSmu->gfxoff.late_disabled &&
                gGfxOffSmu->gfxoff.pending_allow &&
                gGfxOffSmu->gfxoff.disallow_count == 0u) {
                gGfxOffSmu->gfxoff.allow_deadline =
                    power_now_ns() + static_cast<uint64_t>(rdna4gfxoff::kGfxOffIdleDelayMs) * 1000000ull;
                rearm = true;
            }
        }
        if (rearm && sender) {
            (void)sender->setTimeoutMS(rdna4gfxoff::kGfxOffIdleDelayMs);
        }
        return;
    }

    GfxOffNotify notify {};
    uint32_t rearmMs = 0u;
    {
        SmuSeq seq;
        if (!seq.held) return;
        if (!gGfxOffDev || !gGfxOffSmu) return;
        if (!gGfxOffDev->smuOnline || gGfxOffDev->graphicsPowerQuarantined() ||
            gGfxOffSmu->sleepPending || gGfxOffSmu->wakeUnverified) {
            gGfxOffSmu->gfxoff.pending_allow = false;
            return;
        }
        (void)gfxoff_try_idle_allow_locked(*gGfxOffDev, *gGfxOffSmu, power_now_ns(),
                                           &notify, &rearmMs);
    }
    if (rearmMs != 0u && sender) {
        (void)sender->setTimeoutMS(rearmMs);
    }
    gfxoff_flush_notify(notify);
}

// Always called OUTSIDE SmuSeq; release gGfxOffTimerLock before touching the
// workloop timer so gGfxOffTimerLock never nests over gGfxOffWL.
void gfxoff_sync_timer(SMUContext &smu) {
    if (__atomic_load_n(&gGfxOffCbThread, __ATOMIC_ACQUIRE) == current_thread()) {
        return;
    }
    IOLock *tl = __atomic_load_n(&gGfxOffTimerLock, __ATOMIC_ACQUIRE);
    if (!tl) return;
    IOTimerEventSource *timer = nullptr;
    IOWorkLoop         *wl    = nullptr;
    bool wantArm = false;
    IOLockLock(tl);
    if (gGfxOffTimer && gGfxOffWL) {
        timer = gGfxOffTimer;
        wl    = gGfxOffWL;
        timer->retain();
        wl->retain();
        {
            SmuSeq seq;
            if (seq.held && gGfxOffSmu == &smu && gGfxOffDev != nullptr) {
                wantArm = smu.gfxoff.hw_enabled && !smu.gfxoff.faulted &&
                          !smu.gfxoff.late_disabled && smu.gfxoff.pending_allow &&
                          smu.gfxoff.disallow_count == 0u && !smu.sleepPending &&
                          !smu.wakeUnverified && gGfxOffDev->smuOnline;
            }
        }
    }
    IOLockUnlock(tl);
    if (timer) {
        if (wantArm) {
            (void)timer->setTimeoutMS(rdna4gfxoff::kGfxOffIdleDelayMs);
        } else {
            timer->cancelTimeout();
        }
        timer->release();
    }
    if (wl) {
        wl->release();
    }
}

bool gfxoff_setup_timer() {
    IOLock *tl = gfxoff_timer_lock();
    if (!tl) return false;
    IOLockLock(tl);
    const bool exists = (gGfxOffWL != nullptr && gGfxOffTimer != nullptr);
    IOLockUnlock(tl);
    if (exists) return true;

    IOWorkLoop *wl = IOWorkLoop::workLoop();
    if (!wl) return false;
    IOTimerEventSource *timer = IOTimerEventSource::timerEventSource(wl, &gfxoff_idle_timer_cb);
    if (!timer || wl->addEventSource(timer) != kIOReturnSuccess) {
        if (timer) timer->release();
        wl->release();
        return false;
    }
    timer->enable();

    bool ready = false;
    IOLockLock(tl);
    if (!gGfxOffWL) {
        gGfxOffWL    = wl;
        gGfxOffTimer = timer;
        wl           = nullptr;
        timer        = nullptr;
    }
    ready = (gGfxOffWL != nullptr && gGfxOffTimer != nullptr);
    IOLockUnlock(tl);

    if (timer) {
        timer->disable();
        timer->cancelTimeout();
        if (wl) wl->removeEventSource(timer);
        timer->release();
    }
    if (wl) wl->release();
    return ready;
}

void gfxoff_destroy_timer() {
    IOTimerEventSource *timer = nullptr;
    IOWorkLoop         *wl    = nullptr;
    IOLock *tl = __atomic_load_n(&gGfxOffTimerLock, __ATOMIC_ACQUIRE);
    if (tl) IOLockLock(tl);
    timer = gGfxOffTimer; gGfxOffTimer = nullptr;
    wl    = gGfxOffWL;    gGfxOffWL    = nullptr;
    if (tl) IOLockUnlock(tl);

    if (timer) {
        timer->disable();
        timer->cancelTimeout();
        if (wl) wl->removeEventSource(timer);
        timer->release();
    }
    if (wl) wl->release();
}
#else
void gfxoff_sync_timer(SMUContext &) {}
bool gfxoff_setup_timer() { return true; }
void gfxoff_destroy_timer() {}
#endif

// ---- Activity-driven GFXCLK Idle-DPM governor state ----
DeviceContext *gIdleDpmDev       = nullptr;
SMUContext    *gIdleDpmSmu       = nullptr;
[[maybe_unused]] IdleDpmBusyFn  gIdleDpmBusyFn    = nullptr;
[[maybe_unused]] void          *gIdleDpmBusyCtx   = nullptr;
[[maybe_unused]] IdleDpmBusyFn  gIdleDpmKcqBusyFn = nullptr;
[[maybe_unused]] void          *gIdleDpmKcqBusyCtx = nullptr;
[[maybe_unused]] IdleDpmUmqFn   gIdleDpmUmqFn     = nullptr;
[[maybe_unused]] bool           gIdleDpmUmqBusy   = false; // last user-queue check found work; workloop only

volatile uint32_t gIdleDpmInLow         = 0u;
volatile uint32_t gIdleDpmWantBoost     = 0u;
volatile uint32_t gIdleDpmLightSubmits  = 0u;
volatile uint32_t gIdleDpmWsSubmits     = 0u;
volatile uint32_t gIdleDpmLowProbeArmed = 0u;
volatile uint32_t gIdleDpmTimerArmed    = 0u;
volatile uint32_t gIdleDpmInCb          = 0u;
volatile uint32_t gIdleDpmStopping      = 1u;
volatile uint64_t gIdleDpmLastActNs     = 0ull;
volatile uint64_t gIdleDpmLowProbeArmNs = 0ull;
volatile uint32_t gSmuLastGfxActPct     = rdna4pwr::kIdleDpmUnknownActivityPct;
volatile uint64_t gSmuLastGfxActNs      = 0ull;

constexpr uint32_t kIdleDpmPollMs = 250u;

void smu_cache_gfx_activity(uint32_t pct, uint64_t nowNs) {
    if (pct > 100u) return;
    __atomic_store_n(&gSmuLastGfxActPct, pct, __ATOMIC_RELAXED);
    __atomic_store_n(&gSmuLastGfxActNs, nowNs, __ATOMIC_RELEASE);
}

uint32_t smu_cached_gfx_activity_at(uint64_t nowNs) {
    const uint64_t ts = __atomic_load_n(&gSmuLastGfxActNs, __ATOMIC_ACQUIRE);
    if (!rdna4pwr::idle_dpm_activity_cache_fresh(ts, nowNs, rdna4pwr::kIdleDpmActStaleNs)) {
        return rdna4pwr::kIdleDpmUnknownActivityPct;
    }
    const uint32_t pct = __atomic_load_n(&gSmuLastGfxActPct, __ATOMIC_RELAXED);
    return (pct <= 100u) ? pct : rdna4pwr::kIdleDpmUnknownActivityPct;
}

#ifdef KERNEL
uint32_t smu_sample_gfx_activity_locked(const DeviceContext &dev, uint64_t nowNs,
                                        uint64_t maxAgeNs, uint64_t minFreshNs = 0ull) {
    const uint64_t ts = __atomic_load_n(&gSmuLastGfxActNs, __ATOMIC_ACQUIRE);
    if (rdna4pwr::idle_dpm_activity_cache_fresh(ts, nowNs, maxAgeNs, minFreshNs)) {
        const uint32_t pct = __atomic_load_n(&gSmuLastGfxActPct, __ATOMIC_RELAXED);
        if (pct <= 100u) return pct;
    }
    SmuMetricsResult res {};
    if (smu_read_metrics(dev, &res) == kIOReturnSuccess &&
        res.layout_verified && res.values_plausible) {
        return res.metrics.AverageGfxActivity;
    }
    return rdna4pwr::idle_dpm_activity_cache_fresh(ts, nowNs, rdna4pwr::kIdleDpmActStaleNs, minFreshNs)
               ? smu_cached_gfx_activity_at(nowNs)
               : rdna4pwr::kIdleDpmUnknownActivityPct;
}
#endif

#ifdef KERNEL
IOLock *volatile    gIdleDpmCtlLock  = nullptr;
IOWorkLoop         *gIdleDpmWorkLoop = nullptr;
IOTimerEventSource *gIdleDpmTimer    = nullptr;
IOTimerEventSource *gIdleDpmUmqTimer = nullptr; // runs only while Low

void smu_idle_dpm_arm_timer_ms(uint32_t ms) {
    IOLock *l = __atomic_load_n(&gIdleDpmCtlLock, __ATOMIC_ACQUIRE);
    if (!l) return;
    IOLockLock(l);
    if (gIdleDpmTimer && __atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) == 0u) {
        __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        if (gIdleDpmTimer->setTimeoutMS(ms) != kIOReturnSuccess) {
            __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
        }
    }
    IOLockUnlock(l);
}

// Non-blocking workloop kick: skips setTimeoutMS while the callback holds the gate
// across SMU RPCs (Dekker-paired with the callback exit re-check).
void smu_idle_dpm_kick_async_ms(uint32_t ms, bool overrideArmed) {
    if (__atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) != 0u) return;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gIdleDpmInCb, __ATOMIC_SEQ_CST) != 0u) return;
    if (!overrideArmed && __atomic_load_n(&gIdleDpmTimerArmed, __ATOMIC_SEQ_CST) != 0u) return;
    IOLock *l = __atomic_load_n(&gIdleDpmCtlLock, __ATOMIC_ACQUIRE);
    if (!l) return;
    if (!IOLockTryLock(l)) return;
    if (gIdleDpmTimer &&
        __atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&gIdleDpmInCb, __ATOMIC_SEQ_CST) == 0u &&
        (overrideArmed || __atomic_load_n(&gIdleDpmTimerArmed, __ATOMIC_SEQ_CST) == 0u)) {
        __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        if (gIdleDpmTimer->setTimeoutMS(ms) != kIOReturnSuccess) {
            __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
        }
    }
    IOLockUnlock(l);
}

// User queues are kicked by a doorbell write, so no submit hint reaches the governor while it is Low.
void idle_dpm_umq_timer_cb(OSObject *, IOTimerEventSource *sender) {
    if (__atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gIdleDpmInLow, __ATOMIC_ACQUIRE) == 0u || !gIdleDpmUmqFn) {
        return;
    }
    const rdna4pwr::UmqActivity activity = gIdleDpmUmqFn();
    const bool busyBefore = gIdleDpmUmqBusy;
    gIdleDpmUmqBusy = (activity != rdna4pwr::UmqActivity::None);
    const rdna4pwr::UmqWatchHint hint = rdna4pwr::idle_dpm_umq_watch(activity, busyBefore);
    if (hint.note) smu_idle_dpm_note_activity(/*canBlock=*/false, hint.heavy);
    if (hint.compute) compute_power_note_kcq_submit(/*directCompute=*/true);
    (void)sender->setTimeoutMS(gIdleDpmUmqBusy && !busyBefore ? rdna4pwr::kIdleDpmUmqConfirmMs
                                                              : rdna4pwr::kIdleDpmUmqWatchMs);
}

void idle_dpm_timer_cb(OSObject *, IOTimerEventSource *sender) {
    if (__atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) != 0u) {
        __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
        return;
    }

    __atomic_store_n(&gIdleDpmInCb, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);

    const bool computeBusy = (gIdleDpmKcqBusyFn != nullptr) && gIdleDpmKcqBusyFn(gIdleDpmKcqBusyCtx);
    const bool hwBusy      = computeBusy || ((gIdleDpmBusyFn != nullptr) && gIdleDpmBusyFn(gIdleDpmBusyCtx));
    uint32_t nextTimerMs = 0u;
    bool activeGate = false;
    {
        SmuSeq seq;
        if (seq.held && __atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) == 0u) {
            DeviceContext *dev = gIdleDpmDev;
            SMUContext    *smu = gIdleDpmSmu;
            if (dev && smu && dev->smuOnline &&
                !dev->graphicsPowerQuarantined() && !smu->wakeUnverified) {
                if (smu->sleepPending) {
                    nextTimerMs = kIdleDpmPollMs;
                } else {
                    activeGate = true;
                    rdna4pwr::IdleDpmGovernor &gov = smu->idleDpm;
                    const uint64_t lastAtom = __atomic_load_n(&gIdleDpmLastActNs, __ATOMIC_ACQUIRE);
                    if (lastAtom > gov.lastActiveNs) gov.lastActiveNs = lastAtom;

                    const bool wantBoost =
                        (__atomic_exchange_n(&gIdleDpmWantBoost, 0u, __ATOMIC_ACQ_REL) != 0u);
                    const uint64_t nowNs = power_now_ns();
                    uint32_t gfxActPct = smu_cached_gfx_activity_at(nowNs);
                    rdna4pwr::IdleDpmAction act = rdna4pwr::IdleDpmAction::None;
                    bool resetLowWin = false;

                    if (wantBoost) {
                        act = gov.on_activity(nowNs);
                        resetLowWin = true;
                    } else if (gov.is_low()) {
                        const uint32_t cnt = __atomic_load_n(&gIdleDpmLightSubmits, __ATOMIC_ACQUIRE);
                        const uint32_t wsCnt = __atomic_load_n(&gIdleDpmWsSubmits, __ATOMIC_ACQUIRE);
                        const bool wsAnim = (wsCnt >= rdna4pwr::kIdleDpmWsAnimSubmits);
                        if ((!wsAnim && (cnt > 0u || hwBusy)) || compute_power_needs_poll()) {
                            const uint64_t minFreshNs =
                                __atomic_load_n(&gIdleDpmLowProbeArmNs, __ATOMIC_ACQUIRE);
                            gfxActPct = smu_sample_gfx_activity_locked(
                                *dev, nowNs, rdna4pwr::kIdleDpmProbeActRefreshNs, minFreshNs);
                        }
                        act = gov.on_low_probe(nowNs, hwBusy, cnt, &nextTimerMs, &resetLowWin,
                                               gfxActPct, computeBusy, wsCnt);
                    } else {
                        const uint32_t sampled =
                            __atomic_exchange_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_ACQ_REL);
                        const uint32_t wsSampled =
                            __atomic_exchange_n(&gIdleDpmWsSubmits, 0u, __ATOMIC_ACQ_REL);
                        if (gov.active() || compute_power_needs_poll()) {
                            gfxActPct = smu_sample_gfx_activity_locked(
                                *dev, nowNs, rdna4pwr::kIdleDpmAutoActRefreshNs);
                        }
                        act = gov.on_tick(nowNs, hwBusy, sampled, gfxActPct, computeBusy, wsSampled);
                    }

                    if (act == rdna4pwr::IdleDpmAction::SetAuto) {
                        const kern_return_t r = smu_set_power_state(*dev, SMUPowerState::Auto);
                        gov.commit(act, r == kIOReturnSuccess);
                        if (r == kIOReturnSuccess) {
                            __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
                            __atomic_store_n(&gIdleDpmWsSubmits, 0u, __ATOMIC_RELEASE);
                            __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
                            __atomic_store_n(&gIdleDpmLowProbeArmNs, 0ull, __ATOMIC_RELEASE);
                        }
                    } else if (act == rdna4pwr::IdleDpmAction::SetLow) {
                        const kern_return_t r = smu_set_power_state(*dev, SMUPowerState::Low);
                        gov.commit(act, r == kIOReturnSuccess);
                        if (r == kIOReturnSuccess) {
                            __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
                            __atomic_store_n(&gIdleDpmWsSubmits, 0u, __ATOMIC_RELEASE);
                            __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
                            __atomic_store_n(&gIdleDpmLowProbeArmNs, 0ull, __ATOMIC_RELEASE);
                        }
                    } else if (resetLowWin) {
                        __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
                        __atomic_store_n(&gIdleDpmWsSubmits, 0u, __ATOMIC_RELEASE);
                        __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
                        __atomic_store_n(&gIdleDpmLowProbeArmNs, 0ull, __ATOMIC_RELEASE);
                        if (nextTimerMs == 0u && gov.active() && gov.is_low() &&
                            __atomic_load_n(&gIdleDpmLightSubmits, __ATOMIC_ACQUIRE) > 0u &&
                            __atomic_exchange_n(&gIdleDpmLowProbeArmed, 1u, __ATOMIC_ACQ_REL) == 0u) {
                            __atomic_store_n(&gIdleDpmLowProbeArmNs, nowNs, __ATOMIC_RELEASE);
                            nextTimerMs = rdna4pwr::kIdleDpmBusyProbeMs;
                        }
                    }

                    const bool isLow = gov.active() && gov.is_low();
                    const bool wasLow =
                        __atomic_exchange_n(&gIdleDpmInLow, isLow ? 1u : 0u, __ATOMIC_ACQ_REL) != 0u;
                    if (isLow && !wasLow) {
                        gIdleDpmUmqBusy = false;
                        if (IOTimerEventSource *t = __atomic_load_n(&gIdleDpmUmqTimer, __ATOMIC_ACQUIRE)) {
                            (void)t->setTimeoutMS(rdna4pwr::kIdleDpmUmqWatchMs);
                        }
                    }
                    compute_power_tick(nowNs, gfxActPct, /*knownComputeBusy=*/computeBusy);
                    if ((gov.active() && !gov.is_low()) || compute_power_needs_poll()) {
                        if (nextTimerMs == 0u || nextTimerMs > kIdleDpmPollMs) {
                            nextTimerMs = kIdleDpmPollMs;
                        }
                    }
                }
            }
        }
    }

    if (nextTimerMs == 0u) {
        __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(&gIdleDpmInCb, 0u, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    if (activeGate && __atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) == 0u) {
        if (__atomic_load_n(&gIdleDpmWantBoost, __ATOMIC_SEQ_CST) != 0u ||
            compute_power_needs_immediate_tick()) {
            nextTimerMs = 1u;
            __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        } else if (nextTimerMs == 0u &&
                   __atomic_load_n(&gIdleDpmLowProbeArmed, __ATOMIC_SEQ_CST) != 0u &&
                   __atomic_load_n(&gIdleDpmInLow, __ATOMIC_ACQUIRE) != 0u) {
            nextTimerMs = rdna4pwr::kIdleDpmBusyProbeMs;
            __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        } else if (nextTimerMs == 0u && compute_power_needs_poll()) {
            nextTimerMs = kIdleDpmPollMs;
            __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        }
    }

    if (nextTimerMs > 0u && sender &&
        __atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) == 0u) {
        if (sender->setTimeoutMS(nextTimerMs) != kIOReturnSuccess) {
            __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
        }
    }
}
#else
void smu_idle_dpm_arm_timer_ms(uint32_t) {}
void smu_idle_dpm_kick_async_ms(uint32_t, bool) {}
#endif

} // namespace

// ---- Power state, DPM queries, workload mask, metrics ----

bool smu_query_dpm_min_mhz(const DeviceContext &dev, uint32_t clk, uint32_t *outMhz) {
    if (outMhz) *outMhz = 0u;
    if (!dev.smuOnline) return false;

    SmuSeq seq;
    if (!seq.held) return false;

    uint32_t rawFreq = 0u;
    if (smu_send_msg_with_param(dev, PPSMC::GetDpmFreqByIndex,
                                (clk << 16) | 0u, &rawFreq) != kIOReturnSuccess) {
        return false;
    }
    const uint32_t mhz = rawFreq & 0xFFFFu;
    if (mhz == 0u || mhz > 5000u) return false;
    if (outMhz) *outMhz = mhz;
    return true;
}

bool smu_query_dpm_max_mhz(const DeviceContext &dev, uint32_t clk, uint32_t *outMhz) {
    if (outMhz) *outMhz = 0u;
    if (!dev.smuOnline) return false;

    SmuSeq seq;
    if (!seq.held) return false;

    uint32_t rawCount = 0u;
    if (smu_send_msg_with_param(dev, PPSMC::GetDpmFreqByIndex,
                                (clk << 16) | 0xFFu, &rawCount) != kIOReturnSuccess) {
        return false;
    }
    const bool fine = (rawCount & 0x80000000u) != 0u;
    const uint32_t count = fine ? 2u : (rawCount & 0xFFu);
    if (count == 0u || count > 16u) return false;

    uint32_t rawFreq = 0u;
    if (smu_send_msg_with_param(dev, PPSMC::GetDpmFreqByIndex,
                                (clk << 16) | (count - 1u), &rawFreq) != kIOReturnSuccess) {
        return false;
    }
    const uint32_t mhz = rawFreq & 0xFFFFu;
    if (mhz == 0u || mhz > 5000u) return false;
    if (outMhz) *outMhz = mhz;
    return true;
}

namespace {
volatile uint32_t gUserSoftGfxRangePacked { 0u }; // low 16 = minMhz, high 16 = maxMhz

inline rdna4pwr::SoftGfxclkRange load_user_soft_gfxclk_range() {
    const uint32_t packed = __atomic_load_n(&gUserSoftGfxRangePacked, __ATOMIC_ACQUIRE);
    return rdna4pwr::SoftGfxclkRange {
        static_cast<uint16_t>(packed & 0xFFFFu),
        static_cast<uint16_t>((packed >> 16) & 0xFFFFu),
    };
}
} // namespace

void smu_get_user_soft_gfxclk_range(uint16_t *outMinMhz, uint16_t *outMaxMhz) {
    const rdna4pwr::SoftGfxclkRange r = load_user_soft_gfxclk_range();
    if (outMinMhz) *outMinMhz = r.minMhz;
    if (outMaxMhz) *outMaxMhz = r.maxMhz;
}

kern_return_t smu_set_power_state(const DeviceContext &dev, uint32_t state) {
    if (!dev.smuOnline) return kIOReturnNotReady;

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    if (state > SMUPowerState::Peak) return kIOReturnBadArgument;

    uint32_t peakMhz = 0u;
    if (state == SMUPowerState::Peak) {
        (void)smu_query_dpm_max_mhz(dev, PPCLK::GFXCLK, &peakMhz);
    }

    uint32_t minMhz = 0u;
    uint32_t maxMhz = 0u;
    rdna4pwr::resolve_power_state_gfxclk_range(
        state, load_user_soft_gfxclk_range(), peakMhz, &minMhz, &maxMhz);

    const bool sendMin = (minMhz != 0u) ||
                         (state == SMUPowerState::Auto) ||
                         (state == SMUPowerState::Low) ||
                         (state == SMUPowerState::Nominal);
    kern_return_t firstErr = kIOReturnSuccess;
    if (maxMhz != 0u) {
        const kern_return_t r = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMaxByFreq, (PPCLK::GFXCLK << 16) | (maxMhz & 0xFFFFu), nullptr);
        if (r != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = r;
    }
    if (sendMin) {
        const kern_return_t r = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMinByFreq, (PPCLK::GFXCLK << 16) | (minMhz & 0xFFFFu), nullptr);
        if (r != kIOReturnSuccess && firstErr == kIOReturnSuccess) firstErr = r;
    }
    return firstErr;
}

kern_return_t smu_set_user_soft_gfxclk_range(const DeviceContext &dev,
                                             uint16_t minMhz, uint16_t maxMhz) {
    const uint32_t packed = static_cast<uint32_t>(minMhz) |
                            (static_cast<uint32_t>(maxMhz) << 16);
    __atomic_store_n(&gUserSoftGfxRangePacked, packed, __ATOMIC_RELEASE);
    if (!dev.smuOnline) return kIOReturnNotReady;
    const uint32_t curState = smu_idle_dpm_is_low() ? SMUPowerState::Low : SMUPowerState::Auto;
    return smu_set_power_state(dev, curState);
}

kern_return_t smu_set_soft_freq_range(const DeviceContext &dev, uint32_t clk,
                                      uint32_t minMhz, uint32_t maxMhz) {
    if (!dev.smuOnline) return kIOReturnNotReady;
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    if (maxMhz != 0u) {
        const kern_return_t rMax = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMaxByFreq, (clk << 16) | (maxMhz & 0xFFFFu), nullptr);
        if (rMax != kIOReturnSuccess) return rMax;
    }
    return smu_send_msg_with_param(
        dev, PPSMC::SetSoftMinByFreq, (clk << 16) | (minMhz & 0xFFFFu), nullptr);
}

kern_return_t smu_set_workload_mask(const DeviceContext &dev, uint32_t mask) {
    return compute_power_send_video_mask(dev, mask);
}

namespace {
rdna4dfcstate::State gDfCstate {};
volatile uint32_t gDfCstateAllowedShadow = 1u;
#ifdef KERNEL
volatile uint32_t gUnplugDiagInit = 0u;
volatile uint32_t gUnplugDiagOn = 0u;
#endif
constexpr uint32_t kDiagRccMemsizeDw = 0x0de3u;
} // namespace

bool smu_df_cstate_allowed_now() {
    return __atomic_load_n(&gDfCstateAllowedShadow, __ATOMIC_ACQUIRE) != 0u;
}

bool garnet_unplug_diag_enabled() {
#ifdef KERNEL
    if (__atomic_load_n(&gUnplugDiagInit, __ATOMIC_ACQUIRE) == 0u) {
        uint32_t arg = 0u;
        const bool on = PE_parse_boot_argn("garnet-unplug-diag", &arg, sizeof(arg)) && arg != 0u;
        __atomic_store_n(&gUnplugDiagOn, on ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gUnplugDiagInit, 1u, __ATOMIC_RELEASE);
    }
    return __atomic_load_n(&gUnplugDiagOn, __ATOMIC_ACQUIRE) != 0u;
#else
    return false;
#endif
}

kern_return_t smu_set_external_client_df_cstate_allow(const DeviceContext &dev, bool allow) {
    if (!dev.smuOnline) return kIOReturnNotReady;
    const kern_return_t kr = smu_send_msg_with_param(dev, PPSMC::SetExternalClientDfCstateAllow,
                                                     allow ? 1u : 0u, nullptr);
    if (garnet_unplug_diag_enabled()) {
        const uint32_t alive = dev.rmmio ? RREG32(dev, kDiagRccMemsizeDw) : 0u;
        AMDGPU_LOG("smu", "unplug-diag: df-cstate allow=%u kr=%#x 0de3=%#010x",
                   allow ? 1u : 0u, kr, alive);
    }
    return kr;
}

kern_return_t smu_df_cstate_acquire(const DeviceContext &dev) {
    if (!dev.smuOnline) return kIOReturnNotReady;
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    const rdna4dfcstate::Action act = gDfCstate.acquire_scoped();
    if (act == rdna4dfcstate::Action::Disallow) {
        const kern_return_t kr = smu_set_external_client_df_cstate_allow(dev, false);
        if (kr != kIOReturnSuccess) {
            gDfCstate.rollback_acquire_scoped();
            return kr;
        }
        gDfCstate.commit_disallow();
        __atomic_store_n(&gDfCstateAllowedShadow, 0u, __ATOMIC_RELEASE);
    }
    return kIOReturnSuccess;
}

kern_return_t smu_df_cstate_release(const DeviceContext &dev) {
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    const rdna4dfcstate::Action act = gDfCstate.release_scoped();
    if (act == rdna4dfcstate::Action::Allow) {
        if (!dev.smuOnline) {
            gDfCstate.on_hw_reset();
            __atomic_store_n(&gDfCstateAllowedShadow, 1u, __ATOMIC_RELEASE);
            return kIOReturnNotReady;
        }
        const kern_return_t kr = smu_set_external_client_df_cstate_allow(dev, true);
        if (kr == kIOReturnSuccess) {
            gDfCstate.commit_allow();
            __atomic_store_n(&gDfCstateAllowedShadow, 1u, __ATOMIC_RELEASE);
        }
        return kr;
    }
    return kIOReturnSuccess;
}

kern_return_t smu_df_cstate_set_client(const DeviceContext *dev, rdna4dfcstate::Client client, bool hold) {
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    const rdna4dfcstate::Action act = gDfCstate.set_client(client, hold);
    if (act == rdna4dfcstate::Action::Disallow) {
        if (!dev || !dev->smuOnline) return kIOReturnNotReady;
        const kern_return_t kr = smu_set_external_client_df_cstate_allow(*dev, false);
        if (kr == kIOReturnSuccess) {
            gDfCstate.commit_disallow();
            __atomic_store_n(&gDfCstateAllowedShadow, 0u, __ATOMIC_RELEASE);
        }
        return kr;
    }
    if (act == rdna4dfcstate::Action::Allow) {
        if (!dev || !dev->smuOnline) {
            gDfCstate.on_hw_reset();
            __atomic_store_n(&gDfCstateAllowedShadow, 1u, __ATOMIC_RELEASE);
            return kIOReturnNotReady;
        }
        const kern_return_t kr = smu_set_external_client_df_cstate_allow(*dev, true);
        if (kr == kIOReturnSuccess) {
            gDfCstate.commit_allow();
            __atomic_store_n(&gDfCstateAllowedShadow, 1u, __ATOMIC_RELEASE);
        }
        return kr;
    }
    return kIOReturnSuccess;
}

kern_return_t smu_df_cstate_reapply_after_s3_resume(const DeviceContext &dev) {
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    const rdna4dfcstate::Action act = gDfCstate.reapply_after_s3_resume();
    if (act == rdna4dfcstate::Action::Disallow) {
        if (!dev.smuOnline) return kIOReturnNotReady;
        const kern_return_t kr = smu_set_external_client_df_cstate_allow(dev, false);
        if (kr == kIOReturnSuccess) {
            gDfCstate.commit_disallow();
            __atomic_store_n(&gDfCstateAllowedShadow, 0u, __ATOMIC_RELEASE);
        }
        return kr;
    }
    return kIOReturnSuccess;
}

void smu_df_cstate_on_hw_reset() {
    SmuSeq seq;
    if (!seq.held) return;
    gDfCstate.on_hw_reset();
    __atomic_store_n(&gDfCstateAllowedShadow, 1u, __ATOMIC_RELEASE);
}

ScopedDfCstateGuard::ScopedDfCstateGuard(const DeviceContext *dev, bool active)
    : dev_(active ? dev : nullptr) {
    if (!dev_) return;
    status_ = smu_df_cstate_acquire(*dev_);
    acquired_ = (status_ == kIOReturnSuccess);
}

ScopedDfCstateGuard::~ScopedDfCstateGuard() {
    if (acquired_ && dev_) {
        (void)smu_df_cstate_release(*dev_);
    }
}

kern_return_t smu_read_metrics(const DeviceContext &dev, SmuMetricsResult *out) {
    if (!out) return kIOReturnBadArgument;
    *out = SmuMetricsResult {};
    if (!dev.smuOnline) return kIOReturnNotReady;

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    uint32_t ifVer = __atomic_load_n(&dev.smuMetricsIfVersion, __ATOMIC_ACQUIRE);
    if (ifVer == 0u) {
        const kern_return_t ifKr = smu_get_driver_if_version(dev, &ifVer);
        if (ifKr != kIOReturnSuccess) return ifKr;
        if (ifVer != 0u) {
            __atomic_store_n(&dev.smuMetricsIfVersion, ifVer, __ATOMIC_RELEASE);
        }
    }
    out->if_version = ifVer;
    out->layout_verified = smu_driver_if_verified(out->if_version, smu_version_from_device(dev));

    const uint64_t mc = smu_driver_table_mc(dev);
    if (mc == 0ull) return kIOReturnNotReady;

    // Steady-state metrics reads reuse the cached PMFW DRAM address (invalidated on
    // hw_init, S3/BACO/Mode-1 reset, driver-table change, or failed/implausible read).
    const bool dramCached =
        (__atomic_load_n(&dev.smuDriverDramAddrMc, __ATOMIC_ACQUIRE) == mc);
    if (!dramCached) {
        const kern_return_t hiKr = smu_send_msg_with_param(
            dev, PPSMC::SetDriverDramAddrHigh, static_cast<uint32_t>(mc >> 32), nullptr);
        if (hiKr != kIOReturnSuccess) return hiKr;
        const kern_return_t loKr = smu_send_msg_with_param(
            dev, PPSMC::SetDriverDramAddrLow, static_cast<uint32_t>(mc & 0xFFFFFFFFull), nullptr);
        if (loKr != kIOReturnSuccess) return loKr;
        __atomic_store_n(&dev.smuDriverDramAddrMc, mc, __ATOMIC_RELEASE);
    }

    kern_return_t trKr = smu_send_msg_with_param(
        dev, PPSMC::TransferTableSmu2Dram, SMUTable::SMU_METRICS, nullptr);
    if (trKr != kIOReturnSuccess) {
        __atomic_store_n(&dev.smuDriverDramAddrMc, 0ull, __ATOMIC_RELEASE);
        if (!dramCached) return trKr;
        const kern_return_t hiKr = smu_send_msg_with_param(
            dev, PPSMC::SetDriverDramAddrHigh, static_cast<uint32_t>(mc >> 32), nullptr);
        if (hiKr != kIOReturnSuccess) return hiKr;
        const kern_return_t loKr = smu_send_msg_with_param(
            dev, PPSMC::SetDriverDramAddrLow, static_cast<uint32_t>(mc & 0xFFFFFFFFull), nullptr);
        if (loKr != kIOReturnSuccess) return loKr;
        trKr = smu_send_msg_with_param(
            dev, PPSMC::TransferTableSmu2Dram, SMUTable::SMU_METRICS, nullptr);
        if (trKr != kIOReturnSuccess) return trKr;
        __atomic_store_n(&dev.smuDriverDramAddrMc, mc, __ATOMIC_RELEASE);
    }

    // SMU DMAs into VRAM; read back via MM_INDEX/MM_DATA rather than a potentially stale BAR0 mapping.
    const uint64_t slotOff = dev.vramBase + kSMUDriverTableVRAMOffset;
    const bool useVramSlot = (dev.vramMcBase != 0ull && dev.vramLimit != 0ull &&
                              slotOff + kSMUDriverTableSize <= dev.vramLimit &&
                              mc == dev.vramMC(slotOff));
    if (useVramSlot) {
        auto *dst = reinterpret_cast<uint32_t *>(&out->metrics);
        for (uint32_t i = 0u; i < sizeof(SmuMetrics) / 4u; ++i) {
            dst[i] = RVRAM32_via_mm(dev, slotOff + static_cast<uint64_t>(i) * 4ull);
        }
    } else {
        size_t tblSize = 0u;
        void *cpu = smu_driver_table_cpu(dev, &tblSize);
        if (!cpu || tblSize < sizeof(SmuMetrics)) return kIOReturnNotReady;
        memcpy(&out->metrics, cpu, sizeof(SmuMetrics));
    }
    out->values_plausible = smu_metrics_plausible(out->metrics);
    if (!out->values_plausible) {
        __atomic_store_n(&dev.smuDriverDramAddrMc, 0ull, __ATOMIC_RELEASE);
    }
    if (out->layout_verified && out->values_plausible) {
        smu_cache_gfx_activity(out->metrics.AverageGfxActivity, power_now_ns());
    }
    return kIOReturnSuccess;
}

void smu_log_metrics(const SmuMetricsResult &res) {
    const SmuMetrics &m = res.metrics;
    SMU_LOG("metrics: if=0x%x verified=%u plausible=%u gfx=%u MHz uclk=%u MHz "
            "edge=%u C hot=%u C mem=%u C pwr=%u/%u W vddgfx=%u curr=%u act=%u%%",
            res.if_version, res.layout_verified ? 1u : 0u, res.values_plausible ? 1u : 0u,
            smu_effective_gfxclk_mhz(m), m.CurrClock[SMUClk::UCLK],
            m.AvgTemperature[SMUTemp::EDGE], m.AvgTemperature[SMUTemp::HOTSPOT],
            m.AvgTemperature[SMUTemp::MEM],
            m.AverageSocketPower, m.AverageTotalBoardPower,
            m.AvgVoltage[SMUSviPlane::VDD_GFX], m.AvgCurrent[SMUSviPlane::VDD_GFX],
            m.AverageGfxActivity);
}

// ---- GFXOFF refcounted guard & power-event lifecycle ----

void gfxoff_sync_dev_state_locked(const DeviceContext &dev, const SMUContext &smu) {
    const bool powerQuarantined = dev.graphicsPowerQuarantined();
    const bool fastOpen = smu.gfxoff.fast_path_allowed(
        smu.sleepPending, smu.wakeUnverified, powerQuarantined);
    if (!fastOpen) {
        rdna4gfxoff::gfxoff_fast_set_open(&dev.gfxoffFastState, false);
    }
    __atomic_store_n(&dev.gfxoffHwAllowed, !smu.gfxoff.hw_disallowed, __ATOMIC_RELEASE);
    __atomic_store_n(&dev.gfxoffFaulted, smu.gfxoff.faulted, __ATOMIC_RELEASE);
    __atomic_store_n(&dev.gfxoffGuardNeeded,
                     smu.gfxoff.guard_needed(smu.sleepPending, smu.wakeUnverified,
                                             powerQuarantined),
                     __ATOMIC_RELEASE);
    if (fastOpen) {
        rdna4gfxoff::gfxoff_fast_set_open(&dev.gfxoffFastState, true);
    }
}

kern_return_t gfx_off_idle_timer_tick(const DeviceContext &dev, SMUContext &smu,
                                      uint64_t nowNs, uint32_t *rearmMsOut) {
    if (rearmMsOut) *rearmMsOut = 0u;
    GfxOffBusyFn     busyFn      = nullptr;
    void            *busyCtx     = nullptr;
    GfxOffPreAllowFn preAllowFn  = nullptr;
    void            *preAllowCtx = nullptr;
    GfxOffNotify notify {};
    kern_return_t ret = kIOReturnSuccess;
    {
        SmuSeq seq;
        if (!seq.held) return kIOReturnNoResources;
        if (!dev.smuOnline || dev.graphicsPowerQuarantined() ||
            smu.sleepPending || smu.wakeUnverified) {
            smu.gfxoff.pending_allow = false;
            return kIOReturnNotReady;
        }
        if (smu.gfxoff.hw_enabled && !smu.gfxoff.faulted && !smu.gfxoff.late_disabled &&
            smu.gfxoff.pending_allow && smu.gfxoff.disallow_count == 0u &&
            nowNs >= smu.gfxoff.allow_deadline &&
            (gGfxOffBusyFn != nullptr || gGfxOffPreAllowFn != nullptr)) {
            busyFn      = gGfxOffBusyFn;
            busyCtx     = gGfxOffBusyCtx;
            preAllowFn  = gGfxOffPreAllowFn;
            preAllowCtx = gGfxOffPreAllowCtx;
        } else {
            ret = gfxoff_try_idle_allow_locked(dev, smu, nowNs, &notify, rearmMsOut);
        }
    }
    if (busyFn == nullptr && preAllowFn == nullptr) {
        gfxoff_flush_notify(notify);
        return ret;
    }

    const bool busy = (busyFn != nullptr && busyFn(busyCtx)) ||
                      (preAllowFn != nullptr && !preAllowFn(preAllowCtx));
    if (busy) {
        SmuSeq seq;
        if (seq.held && dev.smuOnline && !dev.graphicsPowerQuarantined() &&
            !smu.sleepPending && !smu.wakeUnverified &&
            smu.gfxoff.hw_enabled && !smu.gfxoff.faulted && !smu.gfxoff.late_disabled &&
            smu.gfxoff.pending_allow && smu.gfxoff.disallow_count == 0u) {
            smu.gfxoff.allow_deadline =
                nowNs + static_cast<uint64_t>(rdna4gfxoff::kGfxOffIdleDelayMs) * 1000000ull;
            if (rearmMsOut) *rearmMsOut = rdna4gfxoff::kGfxOffIdleDelayMs;
        }
        return kIOReturnSuccess;
    }

    {
        SmuSeq seq;
        if (!seq.held) return kIOReturnNoResources;
        if (!dev.smuOnline || dev.graphicsPowerQuarantined() ||
            smu.sleepPending || smu.wakeUnverified) {
            smu.gfxoff.pending_allow = false;
            return kIOReturnNotReady;
        }
        ret = gfxoff_try_idle_allow_locked(dev, smu, nowNs, &notify, rearmMsOut);
    }
    gfxoff_flush_notify(notify);
    return ret;
}

kern_return_t gfx_off_boot_init(const DeviceContext &dev, SMUContext &smu,
                                bool bootArgPresent, uint32_t bootArgValue,
                                bool *outArmed, bool allowArm) {
    if (outArmed) *outArmed = false;

    const bool optIn = rdna4gfxoff::gfxoff_hw_opt_in(bootArgPresent, bootArgValue);
    bool timerReady = true;
    if (optIn && allowArm) {
        timerReady = gfxoff_setup_timer();
    }

    bool armed = false;
    bool needSync = false;
    {
        SmuSeq seq;
        if (!seq.held) return kIOReturnNoResources;

        // Fence concurrent ScopedGfxOffGuard bypass/fast-path before mutating or arming GFXOFF.
        rdna4gfxoff::gfxoff_fast_set_open(&dev.gfxoffFastState, false);
        __atomic_store_n(&dev.gfxoffGuardNeeded, true, __ATOMIC_SEQ_CST);

        // Preserve boot-lifetime slow-AllowGfxOff breaker latch across S3 re-init.
        const bool     wasLateDisabled = smu.gfxoff.late_disabled;
        const uint32_t prevLateCount   = smu.gfxoff.late_allow_count;
        const uint64_t prevMaxUs       = smu.gfxoff.max_allow_us;

        smu.gfxoff.configure(bootArgPresent, bootArgValue, /*hysteresis=*/true);
        smu.gfxoff.late_disabled    = wasLateDisabled;
        smu.gfxoff.late_allow_count = prevLateCount;
        smu.gfxoff.max_allow_us     = prevMaxUs;
        smu.sleepPending     = false;
        smu.wakeUnverified   = false;
        smu.shutdownSeen     = false;
        smu.displayWakePhase = 0u;
        smu.displayWakeDev   = nullptr;

        if (optIn && allowArm && timerReady && !smu.gfxoff.late_disabled) {
            armed = smu.gfxoff.arm_while_awake();
            if (armed && dev.smuOnline) {
                smu.gfxoff.pending_allow  = true;
                smu.gfxoff.idle_timer_arms++;
                smu.gfxoff.allow_deadline =
                    power_now_ns() + static_cast<uint64_t>(rdna4gfxoff::kGfxOffIdleDelayMs) * 1000000ull;
                needSync = true;
            }
        }
        gfxoff_sync_dev_state_locked(dev, smu);
        __atomic_store_n(&gGfxOffDev, &dev, __ATOMIC_RELEASE);
        __atomic_store_n(&gGfxOffSmu, &smu, __ATOMIC_RELEASE);
    }
    if (needSync) {
        gfxoff_sync_timer(smu);
    }
    if (outArmed) *outArmed = armed;
    return kIOReturnSuccess;
}

kern_return_t gfx_off_ctrl(const DeviceContext &dev, SMUContext &smu, bool allow) {
    GfxOffNotify notify {};
    kern_return_t ret = kIOReturnInternalError;
    bool syncTimer = false;
    {
        SmuSeq seq;
        if (!seq.held) return kIOReturnNoResources;

        if (!allow) {
            if (dev.graphicsPowerQuarantined() || smu.sleepPending || smu.wakeUnverified) {
                return kIOReturnNotReady;
            }
        }

        const bool wasPending = smu.gfxoff.pending_allow;
        const bool wasFaulted = smu.gfxoff.faulted;
        const rdna4gfxoff::Action act = smu.gfxoff.request(allow, dev.smuOnline);
        switch (act) {
        case rdna4gfxoff::Action::None:
            syncTimer = (wasPending != smu.gfxoff.pending_allow);
            gfxoff_sync_dev_state_locked(dev, smu);
            ret = kIOReturnSuccess;
            break;

        case rdna4gfxoff::Action::Underflow:
            ret = kIOReturnBadArgument;
            break;

        case rdna4gfxoff::Action::Faulted:
            gfxoff_sync_dev_state_locked(dev, smu);
            if (!wasFaulted && smu.gfxoff.faulted) {
                gfxoff_stage_notify_locked(smu, &notify);
            }
            ret = kIOReturnNotReady;
            break;

        case rdna4gfxoff::Action::ScheduleAllow:
            smu.gfxoff.allow_deadline =
                power_now_ns() + static_cast<uint64_t>(rdna4gfxoff::kGfxOffIdleDelayMs) * 1000000ull;
            gfxoff_sync_dev_state_locked(dev, smu);
            syncTimer = true;
            ret = kIOReturnSuccess;
            break;

        case rdna4gfxoff::Action::SendDisallow: {
            syncTimer = true;
            const kern_return_t kr = smu_send_msg(dev, PPSMC::DisallowGfxOff);
            smu.gfxoff.commit(act, kr == kIOReturnSuccess);
            gfxoff_sync_dev_state_locked(dev, smu);
            if (!wasFaulted && smu.gfxoff.faulted) {
                gfxoff_stage_notify_locked(smu, &notify);
            }
            gfxoff_stage_transition_locked(smu, &notify);
            ret = kr;
            break;
        }

        case rdna4gfxoff::Action::SendAllow:
            if (rdna4gfxoff::gfxoff_fast_try_close_for_allow(&dev.gfxoffFastState)) {
                ret = gfxoff_send_allow_locked(dev, smu, &notify);
                syncTimer = smu.gfxoff.late_disabled;
            } else {
                gfxoff_sync_dev_state_locked(dev, smu);
                ret = kIOReturnSuccess;
            }
            break;
        }
    }
    if (syncTimer) {
        gfxoff_sync_timer(smu);
    }
    gfxoff_flush_notify(notify);
    return ret;
}

kern_return_t gfx_off_try_disallow_nonblocking(const DeviceContext &dev, SMUContext &smu) {
    if (!smu_lock_try_enter()) return kIOReturnBusy;
    kern_return_t ret = kIOReturnSuccess;
    if (dev.graphicsPowerQuarantined() || smu.sleepPending || smu.wakeUnverified) {
        ret = kIOReturnNotReady;
    } else {
        const rdna4gfxoff::Action act = smu.gfxoff.try_acquire_nonblocking();
        if (act == rdna4gfxoff::Action::None) {
            gfxoff_sync_dev_state_locked(dev, smu);
            ret = kIOReturnSuccess;
        } else if (act == rdna4gfxoff::Action::SendDisallow) {
            ret = kIOReturnBusy;
        } else {
            ret = kIOReturnNotReady;
        }
    }
    smu_lock_exit();
    return ret;
}

kern_return_t gfx_off_teardown(const DeviceContext &dev, SMUContext &smu) {
    kern_return_t result = kIOReturnSuccess;
    {
        SmuSeq seq;
        if (!seq.held) return kIOReturnNoResources;

        rdna4gfxoff::gfxoff_fast_set_open(&dev.gfxoffFastState, false);
        __atomic_store_n(&dev.gfxoffGuardNeeded, true, __ATOMIC_SEQ_CST);
        smu.displayWakePhase = 0u;
        smu.displayWakeDev   = nullptr;

        if (smu.wakeUnverified) {
            if (!rdna4gfxoff::teardown_already_awake_on_shutdown(
                    smu.shutdownSeen, smu.gfxoff.faulted, smu.gfxoff.hw_disallowed)) {
                result = kIOReturnNotReady;
            }
        } else {
            const rdna4gfxoff::Action act = smu.gfxoff.disable_hw();
            if (act == rdna4gfxoff::Action::SendDisallow) {
                if (!dev.smuOnline) {
                    smu.gfxoff.finish_disable(false);
                    result = kIOReturnNotReady;
                } else {
                    const kern_return_t kr = smu_send_msg(dev, PPSMC::DisallowGfxOff);
                    smu.gfxoff.finish_disable(kr == kIOReturnSuccess);
                    result = kr;
                }
            }
        }
        gfxoff_sync_dev_state_locked(dev, smu);

        if ((result == kIOReturnSuccess || smu.shutdownSeen) &&
            __atomic_load_n(&gGfxOffSmu, __ATOMIC_ACQUIRE) == &smu) {
            __atomic_store_n(&gGfxOffDev, static_cast<const DeviceContext *>(nullptr), __ATOMIC_RELEASE);
            __atomic_store_n(&gGfxOffSmu, static_cast<SMUContext *>(nullptr), __ATOMIC_RELEASE);
            gGfxOffBusyFn      = nullptr;
            gGfxOffBusyCtx     = nullptr;
            gGfxOffPreAllowFn  = nullptr;
            gGfxOffPreAllowCtx = nullptr;
        }
    }
    // Destroy workloop timer outside SmuSeq to avoid AB-BA deadlock with timer callback.
    gfxoff_destroy_timer();
    return result;
}

kern_return_t gfx_off_power_event(DeviceContext &dev, SMUContext &smu, GfxOffPowerEvent ev) {
    kern_return_t result = kIOReturnBadArgument;
    bool needSync = false;
    {
        SmuSeq seq;
        if (!seq.held) return kIOReturnNoResources;

        switch (ev) {
        case GfxOffPowerEvent::WillSleep: {
            rdna4gfxoff::gfxoff_fast_set_open(&dev.gfxoffFastState, false);
            __atomic_store_n(&dev.gfxoffGuardNeeded, true, __ATOMIC_SEQ_CST);
            smu_invalidate_metrics_cache(dev);
            compute_power_stop(/*detach=*/false);
            const rdna4gfxoff::Action act = smu.gfxoff.disable_hw();
            kern_return_t kr = kIOReturnSuccess;
            if (act == rdna4gfxoff::Action::SendDisallow && dev.smuOnline) {
                kr = smu_send_msg(dev, PPSMC::DisallowGfxOff);
                smu.gfxoff.finish_disable(kr == kIOReturnSuccess);
            }
            smu.sleepPending           = true;
            dev.gfxoffPowerQuarantined = true;
            smu.displayWakePhase       = smu.shutdownSeen ? 0u : 1u;
            smu.displayWakeDev         = smu.shutdownSeen ? nullptr : &dev;
            needSync                   = true;
            result                     = kr;
            break;
        }

        case GfxOffPowerEvent::WillNotSleep: {
            if (smu.wakeUnverified || smu.shutdownSeen) {
                result = kIOReturnNotReady;
                break;
            }
            if (smu.sleepPending) {
                smu.sleepPending           = false;
                dev.gfxoffPowerQuarantined = false;
                smu.gfxoff.hw_enabled      = false;
                smu.gfxoff.pending_allow   = false;
                smu.displayWakePhase       = 0u;
                smu.displayWakeDev         = nullptr;
                needSync                   = true;
            }
            result = kIOReturnSuccess;
            break;
        }

        case GfxOffPowerEvent::WillPowerOn: {
            rdna4gfxoff::gfxoff_fast_set_open(&dev.gfxoffFastState, false);
            __atomic_store_n(&dev.gfxoffGuardNeeded, true, __ATOMIC_SEQ_CST);
            smu_invalidate_metrics_cache(dev);
            smu.wakeUnverified         = true;
            dev.gfxoffPowerQuarantined = true;
            if (!smu.shutdownSeen && smu.displayWakeDev == &dev &&
                (smu.displayWakePhase == 1u || smu.displayWakePhase == 2u)) {
                smu.displayWakePhase = 2u;
            } else {
                smu.displayWakePhase = 0u;
                smu.displayWakeDev   = nullptr;
            }
            result = kIOReturnSuccess;
            break;
        }

        case GfxOffPowerEvent::HasPoweredOn: {
            rdna4gfxoff::gfxoff_fast_set_open(&dev.gfxoffFastState, false);
            __atomic_store_n(&dev.gfxoffGuardNeeded, true, __ATOMIC_SEQ_CST);
            smu_invalidate_metrics_cache(dev);
            smu.wakeUnverified         = true;
            dev.gfxoffPowerQuarantined = true;
            if (!smu.shutdownSeen && smu.displayWakeDev == &dev &&
                (smu.displayWakePhase == 2u || smu.displayWakePhase == 3u)) {
                smu.displayWakePhase = 3u;
            } else {
                smu.displayWakePhase = 0u;
                smu.displayWakeDev   = nullptr;
            }
            result = kIOReturnSuccess;
            break;
        }

        case GfxOffPowerEvent::Shutdown: {
            rdna4gfxoff::gfxoff_fast_set_open(&dev.gfxoffFastState, false);
            __atomic_store_n(&dev.gfxoffGuardNeeded, true, __ATOMIC_SEQ_CST);
            smu_invalidate_metrics_cache(dev);
            compute_power_stop(/*detach=*/false);
            const bool priorWakeUnverified = smu.wakeUnverified;
            const rdna4gfxoff::Action act = smu.gfxoff.disable_hw();
            if (priorWakeUnverified) {
                // Unverified S3 wake before S5: keep teardown fail-closed so GC MMIO is skipped.
                smu.gfxoff.finish_disable(false);
            } else if (act == rdna4gfxoff::Action::SendDisallow) {
                const kern_return_t kr = dev.smuOnline
                    ? smu_send_msg(dev, PPSMC::DisallowGfxOff)
                    : kIOReturnNotReady;
                smu.gfxoff.finish_disable(kr == kIOReturnSuccess);
            }
            smu.shutdownSeen           = true;
            smu.sleepPending           = true;
            smu.wakeUnverified         = true;
            dev.gfxoffPowerQuarantined = true;
            smu.displayWakePhase       = 0u;
            smu.displayWakeDev         = nullptr;
            needSync                   = true;
            result                     = kIOReturnSuccess;
            break;
        }
        }
        gfxoff_sync_dev_state_locked(dev, smu);
    }
    if (needSync) {
        gfxoff_sync_timer(smu);
    }
    return result;
}

void gfx_off_s3_reset(DeviceContext &dev, SMUContext &smu) {
    SmuSeq seq;
    if (!seq.held) return;
    smu_invalidate_metrics_cache(dev);
    const bool     wasLateDisabled = smu.gfxoff.late_disabled;
    const uint32_t prevLateCount   = smu.gfxoff.late_allow_count;
    const uint64_t prevMaxUs       = smu.gfxoff.max_allow_us;
    smu.sleepPending           = false;
    smu.wakeUnverified         = false;
    smu.shutdownSeen           = false;
    smu.displayWakePhase       = 0u;
    smu.displayWakeDev         = nullptr;
    dev.gfxoffPowerQuarantined = false;
    smu.gfxoff                 = rdna4gfxoff::GuardState{};
    smu.gfxoff.late_disabled    = wasLateDisabled;
    smu.gfxoff.late_allow_count = prevLateCount;
    smu.gfxoff.max_allow_us     = prevMaxUs;
    gfxoff_sync_dev_state_locked(dev, smu);
    compute_power_on_resume();
}

void gfx_off_set_telemetry_cb(GfxOffTelemetryFn fn, void *ctx) {
    SmuSeq seq;
    if (!seq.held) return;
    gGfxOffTelemFn  = fn;
    gGfxOffTelemCtx = ctx;
}

void gfx_off_set_transition_cb(GfxOffTelemetryFn fn, void *ctx) {
    SmuSeq seq;
    if (!seq.held) return;
    gGfxOffTransFn  = fn;
    gGfxOffTransCtx = ctx;
}

void gfx_off_set_activity_hooks(GfxOffBusyFn busyFn, void *busyCtx,
                                GfxOffPreAllowFn preAllowFn, void *preAllowCtx) {
    SmuSeq seq;
    if (!seq.held) return;
    gGfxOffBusyFn      = busyFn;
    gGfxOffBusyCtx     = busyCtx;
    gGfxOffPreAllowFn  = preAllowFn;
    gGfxOffPreAllowCtx = preAllowCtx;
}

bool gfx_off_telemetry_snapshot(const SMUContext &smu, GfxOffTelemetry *out) {
    if (!out) return false;
    SmuSeq seq;
    if (!seq.held) return false;
    *out = gfxoff_make_telemetry_locked(smu);
    return true;
}

SMUContext *gfx_off_active_context() {
    return __atomic_load_n(&gGfxOffSmu, __ATOMIC_ACQUIRE);
}

ScopedGfxOffGuard::ScopedGfxOffGuard(const DeviceContext &dev, bool active)
    : dev_(active ? &dev : nullptr) {
    if (!active) return;
    SMUContext *smu = __atomic_load_n(&gGfxOffSmu, __ATOMIC_ACQUIRE);
    const DeviceContext *activeDev = __atomic_load_n(&gGfxOffDev, __ATOMIC_ACQUIRE);
    if (!smu || activeDev != &dev) {
        if (dev.graphicsPowerQuarantined()) {
            status_ = kIOReturnNotReady;
        }
        return;
    }
    // Lock-free bypass when GFXOFF is OFF, GC is awake, and no sleep/quarantine fence is set.
    if (!dev.graphicsPowerQuarantined() &&
        !__atomic_load_n(&dev.gfxoffGuardNeeded, __ATOMIC_ACQUIRE)) {
        return;
    }
    // Lock-free awake fast path when GC is already awake (including armed garnet-gfxoff=1).
    // Falls back to SmuSeq only on 0 -> 1 wake from GFXOFF or sleep/quarantine transitions.
    bool markActivity = true;
#ifdef KERNEL
    if (__atomic_load_n(&gGfxOffCbThread, __ATOMIC_ACQUIRE) == current_thread()) {
        markActivity = false;
    }
#endif
    if (!dev.graphicsPowerQuarantined() &&
        rdna4gfxoff::gfxoff_fast_try_acquire(&dev.gfxoffFastState, markActivity)) {
        fastAcquired_ = true;
        status_ = kIOReturnSuccess;
        return;
    }
    status_ = gfx_off_ctrl(dev, *smu, /*allow=*/false);
    acquired_ = (status_ == kIOReturnSuccess);
}

ScopedGfxOffGuard::~ScopedGfxOffGuard() {
    if (!dev_) return;
    if (fastAcquired_) {
        rdna4gfxoff::gfxoff_fast_release(&dev_->gfxoffFastState);
        return;
    }
    if (!acquired_) return;
    SMUContext *smu = __atomic_load_n(&gGfxOffSmu, __ATOMIC_ACQUIRE);
    const DeviceContext *activeDev = __atomic_load_n(&gGfxOffDev, __ATOMIC_ACQUIRE);
    if (smu && activeDev == dev_) {
        (void)gfx_off_ctrl(*dev_, *smu, /*allow=*/true);
    }
}

// ---- Activity-driven SMU idle-DPM governor ----

void smu_idle_dpm_start(DeviceContext &dev, SMUContext &smu,
                        bool dpmEnabled, bool idleClamp,
                        IdleDpmBusyFn hwBusyFn, void *hwBusyCtx,
                        IdleDpmBusyFn kcqBusyFn, void *kcqBusyCtx, IdleDpmUmqFn umqFn) {
    smu_idle_dpm_stop(/*unclampGfxclk=*/false);

#ifdef KERNEL
    if (__atomic_load_n(&gIdleDpmCtlLock, __ATOMIC_ACQUIRE) == nullptr) {
        IOLock *l = IOLockAlloc();
        if (l && !OSCompareAndSwapPtr(nullptr, l,
                                      reinterpret_cast<void *volatile *>(&gIdleDpmCtlLock))) {
            IOLockFree(l);
        }
    }
#endif

    const uint64_t nowNs = power_now_ns();
    {
        SmuSeq seq;
        if (!seq.held) return;
        smu.idleDpm.init(dpmEnabled, idleClamp, nowNs);
        gIdleDpmDev       = &dev;
        gIdleDpmSmu       = &smu;
        gIdleDpmBusyFn    = hwBusyFn;
        gIdleDpmBusyCtx   = hwBusyCtx;
        gIdleDpmKcqBusyFn = kcqBusyFn;
        gIdleDpmKcqBusyCtx = kcqBusyCtx;
        gIdleDpmUmqFn      = umqFn;
        __atomic_store_n(&gIdleDpmLastActNs, nowNs, __ATOMIC_RELEASE);
        __atomic_store_n(&gIdleDpmWantBoost, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIdleDpmWsSubmits, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIdleDpmLowProbeArmNs, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&gIdleDpmInLow, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gSmuLastGfxActPct, rdna4pwr::kIdleDpmUnknownActivityPct, __ATOMIC_RELEASE);
        __atomic_store_n(&gSmuLastGfxActNs, 0ull, __ATOMIC_RELEASE);
    }
    compute_power_init(dev, smu, kcqBusyFn, kcqBusyCtx, rdna4cpw::initial_mode(idleClamp));
    const bool idleActive = smu.idleDpm.active();

#ifdef KERNEL
    IOWorkLoop *wl = IOWorkLoop::workLoop();
    if (!wl) return;
    IOTimerEventSource *timer = IOTimerEventSource::timerEventSource(wl, &idle_dpm_timer_cb);
    if (!timer || wl->addEventSource(timer) != kIOReturnSuccess) {
        if (timer) timer->release();
        wl->release();
        return;
    }
    timer->enable();

    IOTimerEventSource *umqTimer = IOTimerEventSource::timerEventSource(wl, &idle_dpm_umq_timer_cb);
    if (umqTimer && wl->addEventSource(umqTimer) != kIOReturnSuccess) {
        umqTimer->release();
        umqTimer = nullptr;
    }
    if (umqTimer) umqTimer->enable();
    else SMU_LOG("idle-dpm: no user-queue timer; user queues cannot lift the idle clock limit");

    IOLock *l = __atomic_load_n(&gIdleDpmCtlLock, __ATOMIC_ACQUIRE);
    if (l) IOLockLock(l);
    gIdleDpmWorkLoop = wl;
    __atomic_store_n(&gIdleDpmUmqTimer, umqTimer, __ATOMIC_RELEASE);
    gIdleDpmTimer    = timer;
    __atomic_store_n(&gIdleDpmInCb, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmStopping, 0u, __ATOMIC_RELEASE);
    if (idleActive) {
        __atomic_store_n(&gIdleDpmTimerArmed, 1u, __ATOMIC_SEQ_CST);
        if (timer->setTimeoutMS(kIdleDpmPollMs) != kIOReturnSuccess) {
            __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
        }
    }
    if (l) IOLockUnlock(l);
#else
    (void)idleActive;
    __atomic_store_n(&gIdleDpmInCb, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmStopping, 0u, __ATOMIC_RELEASE);
#endif
}

void smu_idle_dpm_stop(bool unclampGfxclk) {
    __atomic_store_n(&gIdleDpmStopping, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmInLow, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmWantBoost, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmWsSubmits, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);

#ifdef KERNEL
    IOTimerEventSource *timer = nullptr;
    IOTimerEventSource *umqTimer = nullptr;
    IOWorkLoop         *wl    = nullptr;
    IOLock *l = __atomic_load_n(&gIdleDpmCtlLock, __ATOMIC_ACQUIRE);
    if (l) IOLockLock(l);
    timer = gIdleDpmTimer;    gIdleDpmTimer    = nullptr;
    umqTimer = __atomic_exchange_n(&gIdleDpmUmqTimer, nullptr, __ATOMIC_ACQ_REL);
    wl    = gIdleDpmWorkLoop; gIdleDpmWorkLoop = nullptr;
    if (l) IOLockUnlock(l);

    if (umqTimer) {
        umqTimer->cancelTimeout();
        umqTimer->disable();
        if (wl) wl->removeEventSource(umqTimer);
    }

    if (timer) {
        timer->cancelTimeout();
        timer->disable();
        if (wl) wl->removeEventSource(timer);
    }
    for (uint32_t ms = 0u;
         ms < 2500u && __atomic_load_n(&gIdleDpmInCb, __ATOMIC_ACQUIRE) != 0u;
         ++ms) {
        IOSleep(1);
    }
    if (umqTimer) umqTimer->release();
    if (timer) timer->release();
    if (wl)    wl->release();
#endif
    __atomic_store_n(&gIdleDpmTimerArmed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gIdleDpmInCb, 0u, __ATOMIC_RELEASE);

    compute_power_stop(/*detach=*/true);

    SmuSeq seq;
    if (seq.held) {
        if (unclampGfxclk && gIdleDpmDev && gIdleDpmSmu) {
            (void)smu_teardown_unclamp_gfxclk(*gIdleDpmDev, *gIdleDpmSmu);
        } else if (gIdleDpmSmu) {
            gIdleDpmSmu->idleDpm.currentState    = rdna4pwr::IdleDpmGovernor::kStateAuto;
            gIdleDpmSmu->idleDpm.lowProbePending = false;
        }
        gIdleDpmDev       = nullptr;
        gIdleDpmSmu       = nullptr;
        gIdleDpmBusyFn    = nullptr;
        gIdleDpmBusyCtx   = nullptr;
        gIdleDpmKcqBusyFn = nullptr;
        gIdleDpmKcqBusyCtx = nullptr;
        gIdleDpmUmqFn      = nullptr;
        __atomic_store_n(&gSmuLastGfxActPct, rdna4pwr::kIdleDpmUnknownActivityPct, __ATOMIC_RELEASE);
        __atomic_store_n(&gSmuLastGfxActNs, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&gIdleDpmLowProbeArmNs, 0ull, __ATOMIC_RELEASE);
    }
}

void smu_idle_dpm_note_activity(bool canBlock, bool heavy) {
    smu_idle_dpm_note_activity(canBlock, heavy, /*wsSession=*/false);
}

void smu_idle_dpm_note_activity(bool canBlock, bool heavy, bool wsSession) {
    if (__atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) != 0u) return;

    if (!heavy) {
        const uint32_t cnt = __atomic_add_fetch(&gIdleDpmLightSubmits, 1u, __ATOMIC_ACQ_REL);
        const uint32_t wsCnt = wsSession
            ? __atomic_add_fetch(&gIdleDpmWsSubmits, 1u, __ATOMIC_ACQ_REL)
            : 0u;
        if (__atomic_load_n(&gIdleDpmInLow, __ATOMIC_ACQUIRE) == 0u) return;
        const uint32_t cachedAct = smu_idle_dpm_cached_gfx_activity_pct();
        if (!rdna4pwr::idle_dpm_light_burst_boost(cnt, wsCnt, cachedAct)) {
            if (__atomic_exchange_n(&gIdleDpmLowProbeArmed, 1u, __ATOMIC_SEQ_CST) == 0u) {
                __atomic_store_n(&gIdleDpmLowProbeArmNs, power_now_ns(), __ATOMIC_RELEASE);
                smu_idle_dpm_kick_async_ms(rdna4pwr::kIdleDpmBusyProbeMs, /*overrideArmed=*/false);
            }
            return;
        }
    }

    const uint64_t nowNs = power_now_ns();
    __atomic_store_n(&gIdleDpmLastActNs, nowNs, __ATOMIC_RELEASE);

    if (__atomic_load_n(&gIdleDpmInLow, __ATOMIC_ACQUIRE) == 0u) return;

    if (!canBlock) {
        if (__atomic_exchange_n(&gIdleDpmWantBoost, 1u, __ATOMIC_SEQ_CST) == 0u) {
            smu_idle_dpm_kick_async_ms(0u, /*overrideArmed=*/true);
        }
        return;
    }

    bool needRearm = false;
    {
        SmuSeq seq;
        if (!seq.held) return;
        if (__atomic_load_n(&gIdleDpmStopping, __ATOMIC_ACQUIRE) != 0u) return;
        DeviceContext *dev = gIdleDpmDev;
        SMUContext    *smu = gIdleDpmSmu;
        if (!dev || !smu || !dev->smuOnline || dev->graphicsPowerQuarantined() ||
            smu->sleepPending || smu->wakeUnverified) {
            return;
        }
        rdna4pwr::IdleDpmGovernor &gov = smu->idleDpm;
        const rdna4pwr::IdleDpmAction act = gov.on_activity(nowNs);
        if (act == rdna4pwr::IdleDpmAction::SetAuto) {
            const kern_return_t r = smu_set_power_state(*dev, SMUPowerState::Auto);
            gov.commit(act, r == kIOReturnSuccess);
            if (r == kIOReturnSuccess) {
                __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gIdleDpmWsSubmits, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gIdleDpmLowProbeArmNs, 0ull, __ATOMIC_RELEASE);
                __atomic_store_n(&gIdleDpmInLow, 0u, __ATOMIC_RELEASE);
                needRearm = true;
            }
        } else if (!gov.active() || !gov.is_low()) {
            __atomic_store_n(&gIdleDpmLightSubmits, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gIdleDpmWsSubmits, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gIdleDpmLowProbeArmed, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gIdleDpmLowProbeArmNs, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&gIdleDpmInLow, 0u, __ATOMIC_RELEASE);
            needRearm = gov.active();
        }
    }
    if (needRearm) smu_idle_dpm_arm_timer_ms(kIdleDpmPollMs);
}

bool smu_idle_dpm_is_low() {
    return __atomic_load_n(&gIdleDpmInLow, __ATOMIC_ACQUIRE) != 0u;
}

uint32_t smu_idle_dpm_cached_gfx_activity_pct() {
    return smu_cached_gfx_activity_at(power_now_ns());
}

void smu_idle_dpm_kick_async(bool immediate) {
    smu_idle_dpm_kick_async_ms(immediate ? 0u : kIdleDpmPollMs, immediate);
}

void smu_idle_dpm_arm_poll() {
    smu_idle_dpm_arm_timer_ms(kIdleDpmPollMs);
}

} // namespace amdgpu
