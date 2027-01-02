// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbVblHpd.cpp: Lock-isolated hardware VBL interrupt dispatch +
// watchdog fallback timer (with level-triggered IRQ ACK recovery), safe
// dispatch drain, and hardware HPD IRQ + debounce/recovery forwarding to
// GarnetDisplayDdc with zero fFbLock contention on the IH interrupt thread.

#include "GarnetPrimaryFramebufferInternal.hpp"

#include <mach/mach_time.h>
#include <pexpert/pexpert.h>

#include "amd/amdgpu_log.h"
#include "amd/garnet_trace_ring.hpp"
#include "amd/garnet_trace_ring_pure.h"
#include "amd/native_disp.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_i2c_aux_xfer.hpp"
#include "garnet_sw_vbl_deadline_pure.h"

using namespace garnet_primary_fb_internal;

namespace {

constexpr uint32_t kMaxPrimarySwVblSlots = 4u;
rdna4swvbl::DeadlineState gPrimarySwVblState[kMaxPrimarySwVblSlots] {};

rdna4swvbl::DeadlineState &sw_vbl_state_for_gpu(uint32_t gpuIndex) {
    return gPrimarySwVblState[(gpuIndex < kMaxPrimarySwVblSlots) ? gpuIndex : 0u];
}

uint64_t sw_vbl_us_to_abs(uint32_t us) {
    uint64_t ticks = 0ull;
    clock_interval_to_absolutetime_interval(us, kMicrosecondScale, &ticks);
    return ticks;
}

} // namespace

uint32_t AMDGarnetPrimaryFramebuffer::vblInitialTimeoutUs() const {
    const uint32_t period = __atomic_load_n(&fVblPeriodUs, __ATOMIC_ACQUIRE);
    return rdna4vbl::initial_timer_us(period, fHwVblArmed);
}

void AMDGarnetPrimaryFramebuffer::setupVblAndHpdTimers() {
    if (!fFbLock || !fVblLock || !fHpdLock) return;
    IOLockLock(fFbLock);
    const bool already = (fWorkLoop != nullptr) ||
                         (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    IOLockUnlock(fFbLock);
    if (already) return;

    IOWorkLoop *wl = IOWorkLoop::workLoop();
    if (!wl) return;

    IOTimerEventSource *vbl = IOTimerEventSource::timerEventSource(
        this, &AMDGarnetPrimaryFramebuffer::vblTimerTrampoline);
    if (vbl && wl->addEventSource(vbl) == kIOReturnSuccess) {
        vbl->enable();
    } else if (vbl) {
        vbl->release();
        vbl = nullptr;
    }

    IOTimerEventSource *hpd = IOTimerEventSource::timerEventSource(
        this, &AMDGarnetPrimaryFramebuffer::hpdTimerTrampoline);
    if (hpd && wl->addEventSource(hpd) == kIOReturnSuccess) {
        hpd->enable();
    } else if (hpd) {
        hpd->release();
        hpd = nullptr;
    }

    IOTimerEventSource *connReplay = IOTimerEventSource::timerEventSource(
        this, &AMDGarnetPrimaryFramebuffer::connectReplayTimerTrampoline);
    if (connReplay && wl->addEventSource(connReplay) == kIOReturnSuccess) {
        connReplay->enable();
    } else if (connReplay) {
        connReplay->release();
        connReplay = nullptr;
    }

    IOTimerEventSource *uclk = IOTimerEventSource::timerEventSource(
        this, &AMDGarnetPrimaryFramebuffer::uclkWatchdogTrampoline);
    if (uclk && wl->addEventSource(uclk) == kIOReturnSuccess) {
        uclk->enable();
    } else if (uclk) {
        uclk->release();
        uclk = nullptr;
    }

    IOTimerEventSource *hdrExit = IOTimerEventSource::timerEventSource(
        this, &AMDGarnetPrimaryFramebuffer::hdrExitTimerTrampoline);
    if (hdrExit && wl->addEventSource(hdrExit) == kIOReturnSuccess) {
        hdrExit->enable();
    } else if (hdrExit) {
        hdrExit->release();
        hdrExit = nullptr;
    }

    IOTimerEventSource *wakeRetry = IOTimerEventSource::timerEventSource(
        this, &AMDGarnetPrimaryFramebuffer::wakeRetryTrampoline);
    if (wakeRetry && wl->addEventSource(wakeRetry) == kIOReturnSuccess) {
        wakeRetry->enable();
    } else if (wakeRetry) {
        wakeRetry->release();
        wakeRetry = nullptr;
    }

    bool install = false;
    IOLockLock(fFbLock);
    if (!fWorkLoop && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
        fWorkLoop     = wl;
        fUclkTimer    = uclk;
        fHdrExitTimer = hdrExit;
        fWakeRetryTimer = wakeRetry;
        IOLockLock(fVblLock);
        fVblTimer = vbl;
        updateVblArmedLocked();
        IOLockUnlock(fVblLock);
        IOLockLock(fHpdLock);
        fHpdTimer = hpd;
        fConnectReplayTimer = connReplay;
        IOLockUnlock(fHpdLock);
        install = true;
    }
    IOLockUnlock(fFbLock);

    if (!install) {
        if (vbl)        { vbl->cancelTimeout();        vbl->disable();        wl->removeEventSource(vbl);        vbl->release(); }
        if (hpd)        { hpd->cancelTimeout();        hpd->disable();        wl->removeEventSource(hpd);        hpd->release(); }
        if (connReplay) { connReplay->cancelTimeout(); connReplay->disable(); wl->removeEventSource(connReplay); connReplay->release(); }
        if (uclk)       { uclk->cancelTimeout();       uclk->disable();       wl->removeEventSource(uclk);       uclk->release(); }
        if (hdrExit)    { hdrExit->cancelTimeout();    hdrExit->disable();    wl->removeEventSource(hdrExit);    hdrExit->release(); }
        if (wakeRetry)  { wakeRetry->cancelTimeout();  wakeRetry->disable();  wl->removeEventSource(wakeRetry);  wakeRetry->release(); }
        wl->release();
    } else {
        scheduleConnectReplayIfOwed();
    }
}

void AMDGarnetPrimaryFramebuffer::teardownVblAndHpdTimers() {
    IOTimerEventSource *vbl = nullptr;
    IOTimerEventSource *hpd = nullptr;
    IOTimerEventSource *connReplay = nullptr;
    IOWorkLoop *wl = nullptr;
    OSObject *vblTarget = nullptr;
    OSObject *connTarget = nullptr;

    if (fVblLock) {
        IOLockLock(fVblLock);
        rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
        vbl = fVblTimer;
        fVblTimer = nullptr;
        vblTarget = fVblSlot.target;
        fVblSlot = IrqSlot{};
        fHwVblArmed = false;
        fLastHwVblNs = 0ull;
        fLastVblDispatchNs = 0ull;
        rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
        updateVblArmedLocked();
        IOLockUnlock(fVblLock);
    }
    if (fHpdLock) {
        IOLockLock(fHpdLock);
        hpd = fHpdTimer;
        fHpdTimer = nullptr;
        connReplay = fConnectReplayTimer;
        fConnectReplayTimer = nullptr;
        connTarget = fConnectSlot.target;
        fConnectSlot = IrqSlot{};
        fConnectOwed.clear_on_stop();
        fHwHpdArmed = false;
        IOLockUnlock(fHpdLock);
    }
    if (fFbLock) {
        IOLockLock(fFbLock);
        wl = fWorkLoop;
        fWorkLoop = nullptr;
        IOLockUnlock(fFbLock);
    }

    if (vbl) {
        vbl->cancelTimeout();
        vbl->disable();
        if (wl) wl->removeEventSource(vbl);
        vbl->release();
    }
    if (hpd) {
        hpd->cancelTimeout();
        hpd->disable();
        if (wl) wl->removeEventSource(hpd);
        hpd->release();
    }
    if (connReplay) {
        connReplay->cancelTimeout();
        connReplay->disable();
        if (wl) wl->removeEventSource(connReplay);
        connReplay->release();
    }
    if (wl) {
        wl->release();
    }
    vblDispatchDrain();
    connectDispatchDrain();
    if (vblTarget) vblTarget->release();
    if (connTarget) connTarget->release();
}

void AMDGarnetPrimaryFramebuffer::vblDispatchDrain() {
    for (uint32_t i = 0u; i < 500u; ++i) {
        if (__atomic_load_n(&fVblInFlight, __ATOMIC_ACQUIRE) == 0u) break;
        IOSleep(1);
    }
}

void AMDGarnetPrimaryFramebuffer::connectDispatchDrain() {
    for (uint32_t i = 0u; i < 500u; ++i) {
        if (__atomic_load_n(&fConnectInFlight, __ATOMIC_ACQUIRE) == 0u) break;
        IOSleep(1);
    }
}

void AMDGarnetPrimaryFramebuffer::fireConnectInterrupt() {
    if (!fHpdLock) return;
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        IOLockLock(fHpdLock);
        fConnectOwed.clear_on_stop();
        IOLockUnlock(fHpdLock);
        return;
    }

    IOFBInterruptProc proc = nullptr;
    OSObject *target = nullptr;
    void *ref = nullptr;

    IOLockLock(fHpdLock);
    const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    if (stopping) {
        fConnectOwed.clear_on_stop();
    } else if (fConnectSlot.used && fConnectSlot.enabled && fConnectSlot.proc) {
        fConnectOwed.consume_on_dispatch();
        proc   = fConnectSlot.proc;
        target = fConnectSlot.target;
        ref    = fConnectSlot.ref;
        if (target) target->retain();
        __atomic_fetch_add(&fConnectInFlight, 1u, __ATOMIC_ACQ_REL);
    } else {
        fConnectOwed.record_missed(false);
    }
    IOLockUnlock(fHpdLock);

    if (proc) {
        proc(target, ref);
        if (target) target->release();
        __atomic_fetch_sub(&fConnectInFlight, 1u, __ATOMIC_ACQ_REL);
    }
}

void AMDGarnetPrimaryFramebuffer::scheduleConnectReplayIfOwed() {
    if (!fHpdLock) return;
    IOTimerEventSource *replayTimer = nullptr;

    IOLockLock(fHpdLock);
    const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    if (stopping) {
        fConnectOwed.clear_on_stop();
    } else {
        const bool slotReady = fConnectSlot.used && fConnectSlot.enabled && (fConnectSlot.proc != nullptr);
        if (fConnectOwed.should_schedule_replay_on_arm(false, slotReady) && fConnectReplayTimer) {
            replayTimer = fConnectReplayTimer;
            replayTimer->retain();
        }
    }
    IOLockUnlock(fHpdLock);

    if (replayTimer) {
        (void)replayTimer->setTimeoutMS(rdna4hpd::kConnectReplayDelayMs);
        replayTimer->release();
    }
}

void AMDGarnetPrimaryFramebuffer::scheduleVblTimerIfEnabled(bool beginBlankDrain) {
    if (!fVblLock) return;
    IOTimerEventSource *vblTimer = nullptr;
    uint32_t initUs = 16667u;
    bool shouldArm = false;
    const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    const bool blanked = (__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u);
    const bool sleeping = (__atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) != 0u);
    const bool blocked = garnet_primary_fb_transitions_blocked();
    IOLockLock(fVblLock);
    rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
    if (stopping || sleeping) {
        rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
    } else if (!blanked) {
        rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
        if (fVblSlot.used && fVblSlot.enabled) {
            initUs = vblInitialTimeoutUs();
            shouldArm = true;
        }
    } else {
        if (beginBlankDrain) {
            (void)rdna4vbl::offline_drain_begin(
                fVblOfflineDrain, /*allowDrain=*/!blocked, /*stopping=*/false,
                fVblSlot.used, fVblSlot.enabled, fVblSlot.proc != nullptr);
        }
        if (fVblOfflineDrain.active && !blocked &&
            fVblSlot.used && fVblSlot.enabled && fVblSlot.proc != nullptr) {
            initUs = rdna4vbl::kOfflineVblDrainPeriodUs;
            shouldArm = true;
        } else {
            rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
        }
    }
    if (fVblTimer) {
        vblTimer = fVblTimer;
        vblTimer->retain();
    }
    IOLockUnlock(fVblLock);
    if (vblTimer) {
        if (shouldArm) {
            (void)vblTimer->setTimeoutUS(initUs);
        } else {
            vblTimer->cancelTimeout();
        }
        vblTimer->release();
    }
}

void AMDGarnetPrimaryFramebuffer::syncHardwareVbl(bool want, GarnetDriver *knownDriver) {
    if (!fVblLock) return;
    const uint32_t otg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);

    if (!want || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u) {
        IOLockLock(fVblLock);
        fHwVblArmed = false;
        rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
        updateVblArmedLocked();
        IOLockUnlock(fVblLock);
        (void)rdna4dcn::primaryVblIrqSet(knownDriver, otg, false);
        return;
    }

    uint32_t arg = 1u;
    if (!rdna4vbl::boot_arg_enabled(PE_parse_boot_argn("garnet-vbl-irq", &arg, sizeof(arg)), arg)) {
        return;
    }

    GarnetDriver *drv = knownDriver ? knownDriver : retainOwnerDriver();
    const bool ownDrv = (knownDriver == nullptr && drv != nullptr);
    const bool armed = drv && rdna4dcn::primaryVblIrqSet(drv, otg, true);
    if (ownDrv) drv->release();

    bool disarmRace = false;
    IOLockLock(fVblLock);
    const bool allowNow = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
                          (__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) == 0u);
    fHwVblArmed = armed && allowNow;
    if (fHwVblArmed) {
        rdna4vbl::reset_storm(fVblStorm);
    }
    rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
    updateVblArmedLocked();
    disarmRace = armed && !fHwVblArmed;
    IOLockUnlock(fVblLock);

    if (disarmRace) {
        (void)rdna4dcn::primaryVblIrqSet(nullptr, otg, false);
    }
}

void AMDGarnetPrimaryFramebuffer::syncHardwareHpd(bool want, GarnetDriver *knownDriver) {
    if (!fHpdLock) return;
    const uint32_t pin = __atomic_load_n(&fHpdPin, __ATOMIC_ACQUIRE);

    if (!want || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        IOLockLock(fHpdLock);
        fHwHpdArmed = false;
        IOLockUnlock(fHpdLock);
        for (uint32_t p = 0u; p < rdna4hpd::kMaxHpdPins; ++p) {
            (void)rdna4dcn::primaryHpdIrqSet(knownDriver, p, false);
        }
        return;
    }

    GarnetDriver *drv = knownDriver ? knownDriver : retainOwnerDriver();
    const bool ownDrv = (knownDriver == nullptr && drv != nullptr);
    const bool disconnected = (__atomic_load_n(&fDisplayConnectedAtomic, __ATOMIC_ACQUIRE) == 0u);
    uint32_t stormTrippedMask = 0u;
    if (disconnected) {
        IOLockLock(fHpdLock);
        for (uint32_t p = 0u; p < rdna4hpd::kMaxHpdPins; ++p) {
            if (fHpdStorm[p].tripped) stormTrippedMask |= (1u << p);
        }
        IOLockUnlock(fHpdLock);
    }
    bool armed = false;
    if (drv) {
        if (disconnected) {
            // Headless / disconnected primary: arm all non-storm-tripped HPD pins
            // so first hotplug on any connector triggers cold-bringup + late promotion.
            for (uint32_t p = 0u; p < rdna4hpd::kMaxHpdPins; ++p) {
                if ((stormTrippedMask & (1u << p)) != 0u) continue;
                if (rdna4dcn::primaryHpdIrqSet(drv, p, true)) {
                    armed = true;
                }
            }
        } else {
            armed = rdna4dcn::primaryHpdIrqSet(drv, pin, true);
        }
    }
    if (ownDrv) drv->release();

    IOLockLock(fHpdLock);
    fHwHpdArmed = armed && (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u);
    for (uint32_t p = 0u; p < rdna4hpd::kMaxHpdPins; ++p) {
        if (!fHpdStorm[p].tripped) {
            rdna4vbl::reset_storm(fHpdStorm[p]);
        }
    }
    IOLockUnlock(fHpdLock);
}

void AMDGarnetPrimaryFramebuffer::armHardwareVblIfReady(GarnetDriver *driver) {
    syncHardwareVbl(true, driver);
}

void AMDGarnetPrimaryFramebuffer::armHardwareHpdIfReady(GarnetDriver *driver) {
    syncHardwareHpd(true, driver);
}

void AMDGarnetPrimaryFramebuffer::vblTimerTrampoline(OSObject *target, IOTimerEventSource *) {
    auto *fb = castPrimaryFb(target);
    if (fb) fb->onVblTimer();
}

void AMDGarnetPrimaryFramebuffer::hpdTimerTrampoline(OSObject *target, IOTimerEventSource *) {
    auto *fb = castPrimaryFb(target);
    if (fb) fb->onHpdTimer();
}

void AMDGarnetPrimaryFramebuffer::connectReplayTimerTrampoline(OSObject *target, IOTimerEventSource *) {
    auto *fb = castPrimaryFb(target);
    if (fb) fb->onConnectReplayTimer();
}

void AMDGarnetPrimaryFramebuffer::onConnectReplayTimer() {
    if (!fHpdLock) return;
    bool owed = false;
    IOLockLock(fHpdLock);
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        fConnectOwed.clear_on_stop();
    } else {
        owed = fConnectOwed.owed;
    }
    IOLockUnlock(fHpdLock);
    if (owed) {
        fireConnectInterrupt();
    }
}

void AMDGarnetPrimaryFramebuffer::onHardwareVbl(uint32_t otg) {
    // Runs on the IH interrupt thread: acquire ONLY lightweight fVblLock (never fFbLock).
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u || !fVblLock) {
        return;
    }
    if (otg != __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE)) return;

    const uint64_t nowNs = fb_now_ns();
    const uint32_t periodUs = __atomic_load_n(&fVblPeriodUs, __ATOMIC_ACQUIRE);
    IOFBInterruptProc proc = nullptr;
    OSObject *target = nullptr;
    void *ref = nullptr;
    bool stormTripped = false;
    uint64_t prevVblNs = 0ull;

    IOLockLock(fVblLock);
    if (rdna4vbl::record_irq(fVblStorm, nowNs)) {
        fHwVblArmed = false;
        stormTripped = true;
        updateVblArmedLocked();
    } else if (fHwVblArmed && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
        fLastHwVblNs = nowNs;
        __atomic_store_n(&fLastVblNsAtomic, nowNs, __ATOMIC_RELEASE);
        __atomic_fetch_add(&fVblCountAtomic, 1ull, __ATOMIC_RELAXED);
        rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
        if (fVblSlot.used && fVblSlot.enabled && fVblSlot.proc &&
            rdna4vbl::should_dispatch_vbl_edge(nowNs, fLastVblDispatchNs, periodUs)) {
            prevVblNs = fLastVblDispatchNs;
            fLastVblDispatchNs = nowNs;
            proc   = fVblSlot.proc;
            target = fVblSlot.target;
            ref    = fVblSlot.ref;
            if (target) target->retain();
            __atomic_fetch_add(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
        }
    }
    IOLockUnlock(fVblLock);

    if (stormTripped) {
        if (GarnetDriver *drv = retainOwnerDriver()) {
            (void)rdna4dcn::primaryVblIrqSet(drv, otg, false);
            drv->release();
        }
        RDNA4LOG("primary-fb: VBL IRQ storm guard tripped on otg=%u (falling back to timer)", otg);
        return;
    }

    // Wake DisplayPipe flip/retire waiters BEFORE invoking IOFramebuffer VBL callback so
    // any callback lock contention can never delay pending-flip or scanout-retire wakeups.
    rdna4disp_notify_vbl(otg);
    if (proc) {
        if (amdgpu::trace_ring_enabled()) {
            const uint64_t periodNs = static_cast<uint64_t>(periodUs) * 1000ull;
            const uint64_t deltaNs = (prevVblNs != 0ull && nowNs > prevVblNs) ? (nowNs - prevVblNs) : periodNs;
            const uint32_t vflags = (prevVblNs != 0ull && periodNs > 0ull && deltaNs > periodNs + (periodNs >> 2u))
                                        ? amdgpu::trace_ring::kTraceFlagVblLate
                                        : 0u;
            amdgpu::trace_ring_emit(RDNA4N_TRACE_EV_OTG_VBLANK, otg, 0u, 0u, 0ull, periodNs, deltaNs, vflags);
        }
        proc(target, ref);
        if (target) target->release();
        __atomic_fetch_sub(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
    }
    // Observe VBL timestamp outside locks.
    rdna4dcn::vrrPacingObserveVbl(otg, nowNs);
}

void AMDGarnetPrimaryFramebuffer::onVblTimer() {
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) != 0u || !fVblLock) {
        return;
    }
    const uint64_t nowAbs = mach_absolute_time();
    uint64_t nowNs = 0ull;
    absolutetime_to_nanoseconds(nowAbs, &nowNs);
    const uint32_t periodUs = __atomic_load_n(&fVblPeriodUs, __ATOMIC_ACQUIRE);

    IOFBInterruptProc proc = nullptr;
    OSObject *target = nullptr;
    void *ref = nullptr;
    uint32_t nextUs = periodUs;
    uint64_t nextAbs = 0ull;
    bool useAbsDeadline = false;
    bool needAckRecover = false;
    bool notifyPipeVbl = false;
    uint32_t notifyOtg = 0xFFFFFFFFu;
    uint64_t prevVblNs = 0ull;
    IOTimerEventSource *vblTimer = nullptr;

    IOLockLock(fVblLock);
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) != 0u) {
        rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
        rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
        IOLockUnlock(fVblLock);
        return;
    }
    if (__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u) {
        // Bounded software VBL drain while DPMS-blanked so IOAccelDisplayPipe::finishTransactionQueue()
        // drains cleanly if kConnectionPower=0 preceded kIOFBNotifyWillPowerOff; never touch HW or notify_vbl.
        rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
        const rdna4vbl::OfflineVblTickAction drainAct = rdna4vbl::offline_drain_on_timer(
            fVblOfflineDrain, garnet_primary_fb_transitions_blocked(),
            fVblSlot.used, fVblSlot.enabled, fVblSlot.proc != nullptr);
        if (drainAct.dispatchCallback &&
            rdna4vbl::should_dispatch_vbl_edge(nowNs, fLastVblDispatchNs, drainAct.nextPeriodUs)) {
            fLastVblDispatchNs = nowNs;
            proc   = fVblSlot.proc;
            target = fVblSlot.target;
            ref    = fVblSlot.ref;
            if (target) target->retain();
            __atomic_fetch_add(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
        }
        nextUs = drainAct.nextPeriodUs;
        if (drainAct.rearmTimer && fVblTimer) {
            vblTimer = fVblTimer;
            vblTimer->retain();
        }
        IOLockUnlock(fVblLock);
    } else {
        rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
        const bool hwActive = fHwVblArmed;
        const bool suppressed = rdna4vbl::should_suppress_timer(hwActive, nowNs, fLastHwVblNs, periodUs);
        nextUs = rdna4vbl::rearm_timer_us(periodUs, hwActive, suppressed);
        if (hwActive && suppressed) {
            rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
        } else {
            needAckRecover = hwActive;
            if (fVblSlot.used && fVblSlot.enabled && fVblSlot.proc &&
                rdna4vbl::should_dispatch_vbl_edge(nowNs, fLastVblDispatchNs, periodUs)) {
                prevVblNs = fLastVblDispatchNs;
                fLastVblDispatchNs = nowNs;
                __atomic_store_n(&fLastVblNsAtomic, nowNs, __ATOMIC_RELEASE);
                __atomic_fetch_add(&fVblCountAtomic, 1ull, __ATOMIC_RELAXED);
                proc   = fVblSlot.proc;
                target = fVblSlot.target;
                ref    = fVblSlot.ref;
                if (target) target->retain();
                __atomic_fetch_add(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
                notifyPipeVbl = true;
                notifyOtg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
            }
        }
        const bool rearm = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
                           fVblSlot.used && fVblSlot.enabled;
        if (rearm && fVblTimer) {
            vblTimer = fVblTimer;
            vblTimer->retain();
            if (!(hwActive && suppressed)) {
                nextAbs = rdna4swvbl::advance(
                    sw_vbl_state_for_gpu(fGpuIndex), nowAbs, sw_vbl_us_to_abs(nextUs));
                useAbsDeadline = (nextAbs != 0ull);
            }
        } else {
            rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
        }
        IOLockUnlock(fVblLock);
    }

    // Recover any wedged level-triggered DCN VBL / HPD (pins 0..3) IRQs outside fVblLock.
    if (needAckRecover) {
        rdna4dcn::primaryVblRecoverAckIfNeeded(__atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE));
        rdna4dcn::primaryHpdRecoverAckAll();
    }

    if (proc) {
        if (notifyPipeVbl && amdgpu::trace_ring_enabled()) {
            const uint64_t periodNs = static_cast<uint64_t>(periodUs) * 1000ull;
            const uint64_t deltaNs = (prevVblNs != 0ull && nowNs > prevVblNs) ? (nowNs - prevVblNs) : periodNs;
            uint32_t vflags = amdgpu::trace_ring::kTraceFlagVblSwFallback;
            if (prevVblNs != 0ull && periodNs > 0ull && deltaNs > periodNs + (periodNs >> 2u)) {
                vflags |= amdgpu::trace_ring::kTraceFlagVblLate;
            }
            amdgpu::trace_ring_emit(RDNA4N_TRACE_EV_OTG_VBLANK, notifyOtg, 0u, 0u, 0ull, periodNs, deltaNs, vflags);
        }
        proc(target, ref);
        if (target) target->release();
        __atomic_fetch_sub(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
        if (notifyPipeVbl && notifyOtg < DCN41_NUM_PIPES) {
            rdna4disp_notify_vbl(notifyOtg);
        }
    }
    if (vblTimer) {
        if (useAbsDeadline) {
            (void)vblTimer->wakeAtTime(nextAbs);
        } else {
            (void)vblTimer->setTimeoutUS(nextUs);
        }
        vblTimer->release();
    }
}

namespace {

constexpr uint32_t kMaxPrimaryShortHpdSlots = 4u;
constexpr uint64_t kShortHpdMinGapNs        = 500000000ULL; // 500 ms minimum gap between short-HPD retrains

struct PrimaryShortHpdRetryState {
    uint32_t retries         { 0u };
    uint64_t lastRetryNs     { 0ULL };
    uint64_t cooldownUntilNs { 0ULL };
};

PrimaryShortHpdRetryState gPrimaryShortHpdState[kMaxPrimaryShortHpdSlots] {};

PrimaryShortHpdRetryState &short_hpd_state_for_gpu(uint32_t gpuIndex) {
    return gPrimaryShortHpdState[(gpuIndex < kMaxPrimaryShortHpdSlots) ? gpuIndex : 0u];
}

bool read_live_hpd_sense(GarnetDriver *drv, uint32_t hpdPin) {
    if (!drv || hpdPin >= rdna4hpd::kMaxHpdPins) return false;
    auto *dev = drv->deviceContext();
    if (!dev || !dev->rmmio) return false;
    const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
                                 ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
                                 : rdna4aux::kDefaultDmuSeg2Base;
    const uint32_t val = drv->mmioRead32(dmuSeg2 + rdna4hpd::hpd_status_reg(hpdPin));
    return val != 0xFFFFFFFFu && rdna4hpd::hpd_sense_connected(val);
}

} // namespace

void AMDGarnetPrimaryFramebuffer::onHardwareHpd(uint32_t hpd, bool isShortPulse, bool senseHigh) {
    // Runs on the IH interrupt thread: acquire ONLY lightweight fHpdLock (never fFbLock).
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fHpdLock ||
        hpd >= rdna4hpd::kMaxHpdPins) {
        return;
    }
    const uint64_t nowNs = fb_now_ns();

    bool stormTripped = false;
    bool isPrimary = false;
    IOTimerEventSource *hpdTimer = nullptr;

    IOLockLock(fHpdLock);
    if (rdna4vbl::record_irq(fHpdStorm[hpd], nowNs)) {
        if (hpd == __atomic_load_n(&fHpdPin, __ATOMIC_ACQUIRE)) {
            fHwHpdArmed = false;
        }
        stormTripped = true;
    } else {
        // On headless boot or after primary unplug (port swap), adopt a rising HPD
        // only if that connector is NOT currently owned by an active/probing secondary display.
        if (__atomic_load_n(&fDisplayConnectedAtomic, __ATOMIC_ACQUIRE) == 0u && senseHigh) {
            const uint32_t secOwnedHpds = rdna4dcn::autoSecondaryOwnedHpdMask();
            if (hpd != __atomic_load_n(&fHpdPin, __ATOMIC_ACQUIRE) &&
                (secOwnedHpds & (1u << hpd)) == 0u) {
                __atomic_store_n(&fActiveOutputFoundAtomic, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&fHpdPin, hpd, __ATOMIC_RELEASE);
            }
        }
        if (hpd == __atomic_load_n(&fHpdPin, __ATOMIC_ACQUIRE)) {
            isPrimary = true;
            fHpdPendingSense = senseHigh ? 1u : 0u;
            fHpdPendingShort = isShortPulse;
            if (!senseHigh) fHpdSawDisconnect = true;
            if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u && fHpdTimer) {
                hpdTimer = fHpdTimer;
                hpdTimer->retain();
            }
        }
    }
    IOLockUnlock(fHpdLock);

    if (stormTripped) {
        if (GarnetDriver *drv = retainOwnerDriver()) {
            (void)rdna4dcn::primaryHpdIrqSet(drv, hpd, false);
            drv->release();
        }
        RDNA4LOG("primary-fb: HPD IRQ storm guard tripped on hpd=%u (masking pin)", hpd);
        return;
    }

    if (!isPrimary) {
        if (GarnetDriver *drv = retainOwnerDriver()) {
            rdna4dcn::autoSecondaryOnHpd(drv, hpd, senseHigh, isShortPulse);
            drv->release();
        }
        return;
    }

    if (hpdTimer) {
        (void)hpdTimer->setTimeoutMS(isShortPulse ? 20u : rdna4hpd::kDefaultDebounceMs);
        hpdTimer->release();
    }
}

void AMDGarnetPrimaryFramebuffer::onHpdTimer() {
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fFbLock || !fHpdLock) return;

    bool connected = true;
    bool isShort = false;
    bool sawDisconnect = false;

    IOLockLock(fHpdLock);
    connected = (fHpdPendingSense != 0u);
    isShort   = fHpdPendingShort;
    sawDisconnect = fHpdSawDisconnect;
    fHpdSawDisconnect = false;
    IOLockUnlock(fHpdLock);

    bool hdrChanged = false;
    bool hdrActive  = false;
    bool didRecover = false;
    bool attemptedRecovery = false;
    bool edidUpdated = false;
    bool coldBroughtUp = false;
    bool sawCpIrq = false;
    GarnetDdcHeadConfig ddcCfg {};

    IOLockLock(fFbLock);
    const bool wasConnected = fDisplayConnected;
    const bool onlineEdge = rdna4hpd::hpd_online_edge(connected, wasConnected, sawDisconnect);
    // A reconnect edge is a full reconnect even if the monitor only emitted an
    // IRQ_HPD after the preceding unplug was coalesced into this debounce.
    if (onlineEdge) isShort = false;
    fDisplayConnected = connected;
    __atomic_store_n(&fDisplayConnectedAtomic, connected ? 1u : 0u, __ATOMIC_RELEASE);

    if (GarnetDriver *drv = retainOwnerDriver()) {
        PrimaryShortHpdRetryState &shortRetry = short_hpd_state_for_gpu(fGpuIndex);
        if (!connected) {
            shortRetry = PrimaryShortHpdRetryState {};
            fWakeRetryPending = false;
            teardownAudioAndVrrLocked(drv, "hpd-unplug");
            // Clear stale HDR10 request/metadata state on unplug so a newly hotplugged
            // monitor never inherits HDR10 PQ signaling from the unplugged monitor.
            fWsaaDeferredModePending = false;
            fHdrExitDefer.cancel();
            fHdrMetaValid = false;
            fHdrRequested = false;
            fHdrPayloadDirty = false;
            fHdrMeta = rdna4modeset::defaultBt2020HdrMeta();
            rdna4dcn::hdrRefWhiteNoteHeadState(0u, false, false, 0u, 0u);
            __atomic_store_n(&fHdrRefWhiteNits, rdna4dcn::hdrRefWhiteEffectiveNits(0u), __ATOMIC_RELEASE);
            fHwCommittedHdrReq = false;
            fHwCommittedHdrMetaValid = false;
            fHwCommittedHdrRefWhiteNits = rdna4dcn::hdrRefWhiteEffectiveNits(0u);
            fHwCommittedHdrMeta = fHdrMeta;
            // Reset per-sink HDMI encoding/SCDC state on unplug, but preserve live
            // hardware transport/FRL/ODM fields while OTG/HPO remains active until a
            // subsequent modeset, DPMS, or S5 shutdown actually tears the link down.
            fHdmiPrior.pixelEncoding  = rdna4hdmi::HdmiPixelEncoding::Rgb444;
            fHdmiPrior.scdcPresent    = false;
            fHdmiPrior.scdcTmdsConfig = 0u;
            if (fHdrActive) {
                fHdrActive = false;
                hdrChanged = true;
                hdrActive = false;
                uint32_t gammaPipes[2] { 0u, 0xFFFFFFFFu };
                const uint32_t gammaPipeCount = activeGammaPipes(gammaPipes);
                if (rdna4dcn::bind(drv) == 0u) {
                    PrimaryLeaseHolder lease(getRegistryEntryID());
                    if (lease.ensure()) {
                        (void)garnet::dcn::sharedDisplayGammaController().setHdr10ActiveForPipes(
                            gammaPipes, gammaPipeCount, false);
                    }
                }
            }
        } else if (fHpdRecoverAllowed &&
                   __atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) == 0u) {
            if (onlineEdge) {
                shortRetry = PrimaryShortHpdRetryState {};
            }
            if (!fActiveOutput.found ||
                __atomic_load_n(&fActiveOutputFoundAtomic, __ATOMIC_ACQUIRE) == 0u) {
                // Headless boot or port swap onto an unlit connector: perform AtomBIOS
                // cold-bringup and fail closed (fDisplayConnected=false) if bringup fails.
                fActiveOutput = rdna4aux::ActiveOutput {};
                syncFrlDigAtomicLocked();
                const uint32_t wantHpd = __atomic_load_n(&fHpdPin, __ATOMIC_ACQUIRE);
                if (coldBringupPrimaryLocked(drv, wantHpd)) {
                    coldBroughtUp = true;
                    edidUpdated = true;
                    didRecover = true;
                    attemptedRecovery = true;
                    rdna4edidmodes::DetailedTiming activeTiming {};
                    const bool haveTiming = rdna4fbprimary::modeForId(fModes, fCurrentMode, &activeTiming);
                    rdna4dcn::vrrRefreshCapabilities(this, fVrr, fEdid, fEdidLen, fDpcdCaps,
                                                     haveTiming ? &activeTiming : nullptr,
                                                     fActiveOutput.isDp);
                    rdna4dcn::audioRefreshCapabilities(this, fAudio, fEdid, fEdidLen, fActiveOutput);
                    if (haveTiming) {
                        syncAudioAndVrrLocked(drv, activeTiming);
                    }
                    if (!rdna4fbprimary::wsaa_state_is_defer(fWsaaState)) {
                        fWsaaDeferredModePending = false;
                    }
                    recordHwCommittedLocked();
                    optimizeDet0AndUclkLocked(drv);
                } else {
                    connected = false;
                    fDisplayConnected = false;
                    __atomic_store_n(&fDisplayConnectedAtomic, 0u, __ATOMIC_RELEASE);
                }
            } else if (isShort && fActiveOutput.found && fActiveOutput.isDp && fActiveOutput.auxValid &&
                rdna4dcn::bind(drv) == 0u) {
                // DP short HPD pulse (IRQ_HPD): abort immediately if live HPD dropped,
                // read DPCD 0x0202..0x0204 under AUX exclusion, and bound retrains per connection.
                const uint64_t nowNs = fb_now_ns();
                if (!read_live_hpd_sense(drv, fActiveOutput.hpd)) {
                    RDNA4LOG("primary-fb: DP short-HPD aborted on otg=%u (live HPD low)", activeOtg());
                } else {
                    const uint8_t lockedAux = static_cast<uint8_t>(fAuxInst);
                    bool linkHealthy = true;
                    bool auxHeld = false;
                    {
                        rdna4dcn::ScopedAuxExclusive auxTxn(lockedAux);
                        auxHeld = auxTxn.held();
                        if (auxHeld) {
                            rdna4dcn::ddc_aux_set_modeset_active(lockedAux, true);
                            PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-hpd-short",
                                                     fMaxDispClkKhz, fMaxDppClkKhz };
                            const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                            uint8_t st[4] {};
                            if (rdna4aux::dpcdRead(hw.auxIo, fActiveOutput.aux,
                                                   fActiveOutput.hpd,
                                                   rdna4hdcp::kDpcdDeviceServiceIrq, st, 4u)) {
                                const uint8_t ack = st[0] & rdna4hdcp::kDpcdIrqCpBit;
                                if (ack != 0u) {
                                    sawCpIrq = true;
                                    // Write 1 to clear only the consumed CP_IRQ bit so unread bits
                                    // (MST DOWN_REP/UP_REQ, AUTOMATED_TEST, SINK_SPECIFIC_IRQ) stay intact.
                                    (void)rdna4aux::dpcdWrite(hw.auxIo, fActiveOutput.aux,
                                                              fActiveOutput.hpd,
                                                              rdna4hdcp::kDpcdDeviceServiceIrq, &ack, 1u);
                                }
                                const uint8_t lanes = (fTrainedLanes >= 1u && fTrainedLanes <= 4u)
                                                          ? fTrainedLanes
                                                          : 4u;
                                linkHealthy = rdna4hpd::dpcd_link_ok(&st[1], lanes, fActiveOutput.isHpo);
                            } else {
                                linkHealthy = false;
                            }
                        }
                    }
                    const bool hpdStillHigh = read_live_hpd_sense(drv, fActiveOutput.hpd);
                    const bool cooldownElapsed =
                        (shortRetry.cooldownUntilNs == 0ULL) || (nowNs >= shortRetry.cooldownUntilNs);
                    const bool gapElapsed =
                        (shortRetry.lastRetryNs == 0ULL) ||
                        (nowNs >= shortRetry.lastRetryNs && (nowNs - shortRetry.lastRetryNs) >= kShortHpdMinGapNs);
                    if (auxHeld && !linkHealthy && hpdStillHigh && !fDpmsBlanked &&
                        cooldownElapsed && gapElapsed) {
                        if (shortRetry.cooldownUntilNs != 0ULL && nowNs >= shortRetry.cooldownUntilNs) {
                            shortRetry.retries = 0u;
                            shortRetry.cooldownUntilNs = 0ULL;
                        }
                        if (shortRetry.retries < rdna4hpd::kDefaultMaxRetries) {
                            shortRetry.retries++;
                            shortRetry.lastRetryNs = nowNs;
                            RDNA4LOG("primary-fb: DP short-HPD detected link drop on otg=%u (attempt %u/%u) — retraining",
                                     activeOtg(), shortRetry.retries, rdna4hpd::kDefaultMaxRetries);
                            attemptedRecovery = true;
                            syncHardwareVbl(false, drv);
                            vblDispatchDrain();
                            markCursorNeedsProgram();
                            const bool prevHpdHdrActive = fHdrActive;
                            bool modeHdrChanged = false;
                            if (applyHardwareModeLocked(fCurrentMode, fCurrentDepth,
                                                        /*forceRetrain=*/true, /*deferPostModePolicy=*/true,
                                                        &modeHdrChanged) ==
                                kIOReturnSuccess) {
                                syncHdr10SignalingLocked(&hdrChanged, &hdrActive);
                                hdrChanged = hdrChanged || modeHdrChanged || (fHdrActive != prevHpdHdrActive);
                                hdrActive = fHdrActive;
                                fWsaaDeferredModePending = rdna4fbprimary::wsaa_state_is_defer(fWsaaState)
                                                               ? fWsaaDeferredModePending
                                                               : false;
                                recordHwCommittedLocked();
                                optimizeDet0AndUclkLocked(drv);
                                didRecover = true;
                                shortRetry.retries = 0u;
                                shortRetry.cooldownUntilNs = 0ULL;
                            } else if (shortRetry.retries >= rdna4hpd::kDefaultMaxRetries) {
                                shortRetry.cooldownUntilNs =
                                    nowNs + static_cast<uint64_t>(rdna4hpd::kDefaultCooldownMs) * 1000000ULL;
                                RDNA4LOG("primary-fb: DP short-HPD retry cap reached on otg=%u; entering %u ms cooldown",
                                         activeOtg(), rdna4hpd::kDefaultCooldownMs);
                            }
                        }
                    } else if (auxHeld && !linkHealthy && !hpdStillHigh) {
                        RDNA4LOG("primary-fb: DP short-HPD retrain skipped on otg=%u (HPD dropped)", activeOtg());
                    }
                    if (auxHeld) {
                        rdna4dcn::ddc_aux_set_modeset_active(lockedAux, false);
                        garnet_ddc_on_modeset_complete(0u);
                    }
                }
            } else {
                // Long HPD reconnect: bracket live EDID AUX read so DDC/CI yields cleanly,
                // then snapshot lockedAux AFTER refreshLiveEdidLocked() in case port swap updated fAuxInst.
                const uint8_t preAux = static_cast<uint8_t>(fAuxInst);
                bool auxHeld = false;
                bool refreshed = false;
                {
                    rdna4dcn::ScopedAuxExclusive auxTxn(preAux);
                    auxHeld = auxTxn.held();
                    if (auxHeld) {
                        rdna4dcn::ddc_aux_set_modeset_active(preAux, true);
                        refreshed = refreshLiveEdidLocked(drv);
                    }
                }
                const uint8_t lockedAux = static_cast<uint8_t>(fAuxInst);
                if (auxHeld && lockedAux != preAux) {
                    rdna4dcn::ddc_aux_set_modeset_active(preAux, false);
                    rdna4dcn::ddc_aux_set_modeset_active(lockedAux, true);
                }
                if (refreshed) {
                    if (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u) {
                        queryClockCapsLocked(drv);
                    }
                    decodeEdidCapsLocked();
                    rebuildModeTableLocked();
                    clampModesAfterRebuildLocked();
                    edidUpdated = true;
                }
                if (!fDpmsBlanked) {
                    IODisplayModeID targetMode = fCurrentMode;
                    rdna4edidmodes::DetailedTiming t {};
                    if (!rdna4fbprimary::modeForId(fModes, targetMode, &t)) {
                        targetMode = static_cast<IODisplayModeID>(fModes.activeModeId);
                    }
                    attemptedRecovery = true;
                    syncHardwareVbl(false, drv);
                    vblDispatchDrain();
                    markCursorNeedsProgram();
                    const bool prevHpdHdrActive = fHdrActive;
                    bool modeHdrChanged = false;
                    if (applyHardwareModeLocked(targetMode, fCurrentDepth,
                                                /*forceRetrain=*/true, /*deferPostModePolicy=*/true,
                                                &modeHdrChanged) ==
                        kIOReturnSuccess) {
                        fCurrentMode = targetMode;
                        publishActiveModeDimsLocked();
                        syncHdr10SignalingLocked(&hdrChanged, &hdrActive);
                        hdrChanged = hdrChanged || modeHdrChanged || (fHdrActive != prevHpdHdrActive);
                        hdrActive = fHdrActive;
                        if (!rdna4fbprimary::wsaa_state_is_defer(fWsaaState)) {
                            fWsaaDeferredModePending = false;
                        }
                        recordHwCommittedLocked();
                        optimizeDet0AndUclkLocked(drv);
                        didRecover = true;
                    }
                } else if (refreshed) {
                    publishActiveModeDimsLocked();
                }
                if (auxHeld) {
                    rdna4dcn::ddc_aux_set_modeset_active(lockedAux, false);
                    garnet_ddc_on_modeset_complete(0u);
                }
            }
        }
        drv->release();
    }

    ddcCfg = buildDdcHeadConfigLocked();
    bool hdcpIsHpo = false, hdcpIsFrl = false;
    const rdna4hdcp::DisplayBinding hdcpBinding = buildHdcpBindingLocked(&hdcpIsHpo, &hdcpIsFrl);
    IOLockUnlock(fFbLock);
    syncWakeRetry(); // an unplug cancels a pending DPMS wake retry

    // Recover any latched level-triggered HPD IRQ (pins 0..3) outside fFbLock.
    rdna4dcn::primaryHpdRecoverAckAll();
    if (!connected) {
        // Re-arm all non-stormed HPD pins while disconnected so a port swap onto
        // any other connector triggers cold-bringup on hotplug.
        syncHardwareHpd(true);
    }

    if (coldBroughtUp) {
        if (GarnetDriver *drv = retainOwnerDriver()) {
            drv->notePrimaryDisplayActive(true);
            registerPeerWithDriver(drv);
            (void)initCursorSlot(drv);
            notify_late_display_available(drv);
            drv->release();
        }
        (void)rdna4disp_refresh_pipes();
        attachDdcUnlocked();
    }

    if (edidUpdated) {
        publishEdidProperty();
        publishTimingRangeProperty();
    }

    // Notify GarnetDisplayDdc and DisplayHdcpController strictly OUTSIDE fFbLock.
    garnet_ddc_on_hpd(0u, connected, &ddcCfg);
    if (!connected) {
        garnet::dcn::sharedDisplayHdcpController().onHpdUnplug(0u);
    } else if (onlineEdge || coldBroughtUp || didRecover) {
        garnet::dcn::sharedDisplayHdcpController().bindHead(0u, hdcpBinding, true, hdcpIsHpo, hdcpIsFrl);
    } else if (sawCpIrq) {
        (void)garnet::dcn::sharedDisplayHdcpController().onCpIrq(0u);
    }
    publishHdcpStateProperty();
    if (hdrChanged) {
        garnet_ddc_set_hdr_active(0u, hdrActive);
    }
    if (didRecover) {
        rdna4disp_on_mode_change();
    }
    if (didRecover || attemptedRecovery) {
        if (GarnetDriver *drv = retainOwnerDriver()) {
            syncHardwareVbl(true, drv);
            scheduleVblTimerIfEnabled();
            drv->release();
        }
        reprogramCursorAfterModeset();
        syncUclkWatchdog();
    }
    syncHdrExitTimer();

    // Never leave a reconnected or retrained link on the previous connector's
    // all-zero fade-to-black LUT.
    if (__atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) == 0u &&
        rdna4hpd::hpd_should_reset_gamma(connected, onlineEdge, isShort, attemptedRecovery)) {
        syncGammaForDisplayTransition(true);
    }

    if (rdna4hpd::hpd_should_fire_connect_interrupt(
            connected, onlineEdge, isShort, edidUpdated, coldBroughtUp)) {
        fireConnectInterrupt();
    }
}

IOReturn AMDGarnetPrimaryFramebuffer::registerForInterruptType(IOSelect interruptType,
                                                               IOFBInterruptProc proc,
                                                               OSObject *target,
                                                               void *ref,
                                                               void **interruptRef) {
    if (!proc || !interruptRef || !fVblLock || !fHpdLock) return kIOReturnBadArgument;
    *interruptRef = nullptr;

    if (interruptType == kIOFBVBLInterruptType) {
        IOTimerEventSource *vblTimer = nullptr;
        OSObject *oldTarget = nullptr;
        uint32_t initUs = 16667u;
        bool needArmHw = false;

        if (target) target->retain();
        IOLockLock(fVblLock);
        rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
        oldTarget        = fVblSlot.target;
        fVblSlot.used    = true;
        fVblSlot.enabled = true;
        fVblSlot.type    = interruptType;
        fVblSlot.proc    = proc;
        fVblSlot.target  = target;
        fVblSlot.ref     = ref;
        fLastVblDispatchNs = 0ull;
        rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
        *interruptRef    = &fVblSlot;
        needArmHw        = !fHwVblArmed && (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u);
        initUs           = vblInitialTimeoutUs();
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u && fVblTimer) {
            vblTimer = fVblTimer;
            vblTimer->retain();
        }
        updateVblArmedLocked();
        IOLockUnlock(fVblLock);

        if (oldTarget) {
            vblDispatchDrain();
            oldTarget->release();
        }
        if (needArmHw) {
            syncHardwareVbl(true);
            initUs = vblInitialTimeoutUs();
        }
        if (vblTimer) {
            (void)vblTimer->setTimeoutUS(initUs);
            vblTimer->release();
        }
        return kIOReturnSuccess;
    }

    if (interruptType == kIOFBConnectInterruptType) {
        OSObject *oldTarget = nullptr;
        if (target) target->retain();
        IOLockLock(fHpdLock);
        oldTarget            = fConnectSlot.target;
        fConnectSlot.used    = true;
        fConnectSlot.enabled = true;
        fConnectSlot.type    = interruptType;
        fConnectSlot.proc    = proc;
        fConnectSlot.target  = target;
        fConnectSlot.ref     = ref;
        *interruptRef        = &fConnectSlot;
        IOLockUnlock(fHpdLock);

        if (oldTarget) {
            connectDispatchDrain();
            oldTarget->release();
        }
        scheduleConnectReplayIfOwed();
        return kIOReturnSuccess;
    }

    return kIOReturnUnsupported;
}

IOReturn AMDGarnetPrimaryFramebuffer::unregisterInterrupt(void *interruptRef) {
    if (!interruptRef || !fVblLock || !fHpdLock) return kIOReturnBadArgument;

    if (interruptRef == &fVblSlot) {
        IOTimerEventSource *vblTimer = nullptr;
        OSObject *oldTarget = nullptr;
        IOLockLock(fVblLock);
        rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
        oldTarget = fVblSlot.target;
        fVblSlot = IrqSlot{};
        fHwVblArmed = false;
        fLastHwVblNs = 0ull;
        fLastVblDispatchNs = 0ull;
        rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
        if (fVblTimer) {
            vblTimer = fVblTimer;
            vblTimer->retain();
        }
        updateVblArmedLocked();
        IOLockUnlock(fVblLock);

        syncHardwareVbl(false);
        if (vblTimer) {
            vblTimer->cancelTimeout();
            vblTimer->release();
        }
        vblDispatchDrain();
        if (oldTarget) oldTarget->release();
        return kIOReturnSuccess;
    }

    if (interruptRef == &fConnectSlot) {
        IOTimerEventSource *replayTimer = nullptr;
        OSObject *oldTarget = nullptr;
        IOLockLock(fHpdLock);
        oldTarget = fConnectSlot.target;
        fConnectSlot = IrqSlot{};
        if (fConnectReplayTimer) {
            replayTimer = fConnectReplayTimer;
            replayTimer->retain();
        }
        IOLockUnlock(fHpdLock);

        if (replayTimer) {
            replayTimer->cancelTimeout();
            replayTimer->release();
        }
        connectDispatchDrain();
        if (oldTarget) oldTarget->release();
        return kIOReturnSuccess;
    }

    return kIOReturnBadArgument;
}

IOReturn AMDGarnetPrimaryFramebuffer::setInterruptState(void *interruptRef, UInt32 state) {
    if (!interruptRef || !fVblLock || !fHpdLock) return kIOReturnBadArgument;

    if (interruptRef == &fVblSlot) {
        bool armVbl = false;
        bool needArmHw = false;
        uint32_t initUs = 16667u;
        IOTimerEventSource *vblTimer = nullptr;
        IOLockLock(fVblLock);
        if (!fVblSlot.used) {
            IOLockUnlock(fVblLock);
            return kIOReturnBadArgument;
        }
        const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
        const bool sleeping = (__atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) != 0u);
        const bool blanked  = (__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u);
        const bool blocked  = garnet_primary_fb_transitions_blocked();
        fVblSlot.enabled = (state != 0u);
        rdna4swvbl::reset(sw_vbl_state_for_gpu(fGpuIndex));
        if (!fVblSlot.enabled || stopping || sleeping) {
            rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
        } else if (blanked) {
            armVbl = rdna4vbl::offline_drain_begin(
                fVblOfflineDrain, /*allowDrain=*/!blocked, /*stopping=*/false,
                fVblSlot.used, fVblSlot.enabled, fVblSlot.proc != nullptr);
            initUs = rdna4vbl::kOfflineVblDrainPeriodUs;
        } else {
            rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
            armVbl    = true;
            needArmHw = !fHwVblArmed;
            initUs    = vblInitialTimeoutUs();
        }
        if (fVblTimer) {
            vblTimer = fVblTimer;
            vblTimer->retain();
        }
        updateVblArmedLocked();
        IOLockUnlock(fVblLock);

        if (needArmHw) {
            syncHardwareVbl(true);
            initUs = vblInitialTimeoutUs();
        }
        if (vblTimer) {
            if (armVbl) (void)vblTimer->setTimeoutUS(initUs);
            else vblTimer->cancelTimeout();
            vblTimer->release();
        }
        return kIOReturnSuccess;
    }

    if (interruptRef == &fConnectSlot) {
        IOTimerEventSource *replayTimer = nullptr;
        bool scheduleReplay = false;
        bool cancelReplay = false;
        IOLockLock(fHpdLock);
        if (!fConnectSlot.used) {
            IOLockUnlock(fHpdLock);
            return kIOReturnBadArgument;
        }
        fConnectSlot.enabled = (state != 0u);
        const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
        if (stopping) {
            fConnectOwed.clear_on_stop();
            cancelReplay = true;
        } else if (fConnectSlot.enabled) {
            const bool slotReady = (fConnectSlot.proc != nullptr);
            scheduleReplay = fConnectOwed.should_schedule_replay_on_arm(false, slotReady);
        } else {
            cancelReplay = true;
        }
        if ((scheduleReplay || cancelReplay) && fConnectReplayTimer) {
            replayTimer = fConnectReplayTimer;
            replayTimer->retain();
        }
        IOLockUnlock(fHpdLock);

        if (replayTimer) {
            if (scheduleReplay) {
                (void)replayTimer->setTimeoutMS(rdna4hpd::kConnectReplayDelayMs);
            } else {
                replayTimer->cancelTimeout();
            }
            replayTimer->release();
        }
        return kIOReturnSuccess;
    }

    return kIOReturnBadArgument;
}
