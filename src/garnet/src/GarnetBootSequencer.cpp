//
//  GarnetBootSequencer.cpp - pure-IOKit boot sequencing for GarnetAccelerator.
//  Holds adjustBusy(+1) on GarnetDriver from before registerService() until the
//  accelerator is born armed (or fails/skips/times out at 15 s AuxKC / 45 s BootKC),
//  so WindowServer's IOKitWaitQuiet observes the finished accelerator on its first start.
//
#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

#include "GarnetBootSequencer.hpp"
#include "GarnetAccelLink.hpp"
#include "GarnetDisplayNub.hpp"
#include "GarnetDriver.hpp"
#include "GarnetDriverInternal.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "syskc_latebind.hpp"
#include "amd/garnet_boot_default_pure.h"
#include "amd/native_agdc_pure.h"
#include "amd/native_disp.h"
#include "amd/native_disp_pure.h"
#include "amd/native_display_identity.h"
#include "amd/native_s1b.h"
#include "amd/native_s1c.h"
#include "amd/amdgpu_log.h"
#include "dcn/agdc_service.hpp"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_hdmi_auto.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IONotifier.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>

#define BTLOG(fmt, ...) AMDGPU_LOG("bootseq", fmt, ##__VA_ARGS__)

namespace {

static const char kAccelBundleId[] = "org.garnet.accel";
constexpr uint32_t kCancelWaitMs   = 1000u;
constexpr uint32_t kActiveHoldCapMs = garnetboot::hold_cap_ms(GARNET_BOOTKC_LATEBIND != 0);

struct CapTimer {
    GarnetDriver       *driver;   // retained for the cap timer's lifetime
    IOWorkLoop         *workLoop;
    IOTimerEventSource *timer;
    uint64_t            gen;
};

struct BootThreadArgs {
    GarnetDriver *driver;
    uint64_t      gen;
};

struct SeqState {
    IOLock   *lock;
    uint64_t  generation;      // monotonic generation; never reset across hold/cancel
    uint64_t  runningGen;      // generation of the currently active boot thread
    uint32_t  holdHeld;        // 1 -> 0 via garnetboot::release_once only
    uint32_t  stateAtomic;     // garnetboot::State mirror for lockless link_admits
    uint32_t  accelUnavailable; // 1 once hold releases in a non-Armed terminal state
    garnetboot::State  state;
    garnetboot::Reason reason;
    garnetboot::Reason preRegReason;
    uint64_t  tHoldStartNs;
    uint64_t  msReady;
    uint64_t  msFbPeer;
    uint64_t  msAgdc;
    uint64_t  msMatch;
    uint64_t  msArm;
    uint64_t  msHold;
    uint32_t  pipes;
    uint32_t  agdcStatus;
    uint32_t  agdcStatusValid;
    uint32_t  primaryFbSeq;
    uint32_t  wranglerReady;
    uint32_t  accelDone;
    uint32_t  accelOk;
    uint32_t  cancelReq;
    uint32_t  threadRunning;
    uint32_t  lateLinkOpen;
    uint32_t  offerActive;
    uint32_t  dispOn;
    uint32_t  dispDegraded;
    IONotifier *wranglerNotifier;
    CapTimer *cap;
    int       wakeEvent;
    int       doneEvent;
};

SeqState gSeq {};
CapTimer *gActiveCap { nullptr };

uint64_t now_ns() {
    uint64_t t = 0, ns = 0;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

uint64_t elapsed_ms_since(uint64_t startNs) {
    const uint64_t cur = now_ns();
    return cur >= startNs ? (cur - startNs) / 1000000ull : 0ull;
}

void ensure_lock() {
    if (gSeq.lock) return;
    IOLock *l = IOLockAlloc();
    if (l && !OSCompareAndSwapPtr(nullptr, l, &gSeq.lock)) IOLockFree(l);
}

void set_state_locked(garnetboot::State st, garnetboot::Reason r) {
    gSeq.state = st;
    gSeq.reason = r;
    __atomic_store_n(&gSeq.stateAtomic, static_cast<uint32_t>(st), __ATOMIC_RELEASE);
}

// Synchronously cancel and drain the IOTimerEventSource cap timer on its serialized
// IOWorkLoop (never freeing timer resources from inside the callback itself).
void disarm_cap() {
    if (!gSeq.lock) return;
    IOLockLock(gSeq.lock);
    CapTimer *c = gSeq.cap;
    gSeq.cap = nullptr;
    IOLockUnlock(gSeq.lock);
    if (!c) return;
    __atomic_store_n(&gActiveCap, static_cast<CapTimer *>(nullptr), __ATOMIC_RELEASE);
    if (c->timer) {
        c->timer->cancelTimeout();
        c->timer->disable();
        if (c->workLoop) c->workLoop->removeEventSource(c->timer);
        c->timer->release();
        c->timer = nullptr;
    }
    if (c->workLoop) {
        c->workLoop->release();
        c->workLoop = nullptr;
    }
    if (c->driver) {
        c->driver->release();
        c->driver = nullptr;
    }
    IOFree(c, sizeof(CapTimer));
}

struct TimingsSnap {
    garnetboot::State  state;
    garnetboot::Reason reason;
    uint64_t msReady, msFbPeer, msAgdc, msMatch, msArm, msHold;
    uint32_t pipes;
    uint32_t agdcStatus;
    uint32_t agdcStatusValid;
};

void publish_status(GarnetDriver *d, const TimingsSnap &t) {
    if (!d) return;
    d->setProperty("Garnet,BootState", garnetboot::state_token(t.state));
    d->setProperty("Garnet,BootReason", garnetboot::reason_token(t.reason));
    if (t.agdcStatusValid != 0u) {
        d->setProperty("Garnet,AgdcStatus", rdna4agdc::status_name(t.agdcStatus));
        d->setProperty("Garnet,AgdcStatusCode", static_cast<unsigned long long>(t.agdcStatus), 32u);
    }
    OSDictionary *dict = OSDictionary::withCapacity(7);
    if (!dict) return;
    const char *keys[7] = { "msReady", "msFbPeer", "msAgdc", "msMatch", "msArm", "msHold", "pipes" };
    const uint64_t vals[7] = { t.msReady, t.msFbPeer, t.msAgdc, t.msMatch, t.msArm, t.msHold, t.pipes };
    bool ok = true;
    for (unsigned i = 0; ok && i < 7u; ++i) {
        OSNumber *n = OSNumber::withNumber(vals[i], 64);
        ok = n && dict->setObject(keys[i], n);
        if (n) n->release();
    }
    if (ok) d->setProperty("Garnet,BootTimings", dict);
    dict->release();
}

void rearm_cap_timer(uint32_t timeoutMs) {
    if (!gSeq.lock || timeoutMs == 0u ||
        __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u) {
        return;
    }
    IOTimerEventSource *timer = nullptr;
    IOLockLock(gSeq.lock);
    if (gSeq.cap && gSeq.cap->timer &&
        __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) != 0u) {
        timer = gSeq.cap->timer;
        timer->retain();
    }
    IOLockUnlock(gSeq.lock);
    if (timer) {
        (void)timer->setTimeoutMS(timeoutMs);
        timer->release();
    }
}

void remove_wrangler_notifier() {
    if (!gSeq.lock) return;
    IONotifier *n = nullptr;
    IOLockLock(gSeq.lock);
    n = gSeq.wranglerNotifier;
    gSeq.wranglerNotifier = nullptr;
    IOLockUnlock(gSeq.lock);
    if (n) n->remove();
}

bool gen_current(uint64_t gen) {
    return garnetboot::boot_thread_gen_current(gen, __atomic_load_n(&gSeq.generation, __ATOMIC_ACQUIRE));
}

// Transition to a terminal state, publish properties, and release adjustBusy once.
void finish_hold(GarnetDriver *d, garnetboot::State finalState, garnetboot::Reason finalReason,
                 uint64_t expectedGen = 0ull) {
    if (expectedGen != 0ull && !gen_current(expectedGen)) return;
    const bool keepLateLink = garnetboot::should_keep_late_link(
        finalState, finalReason,
        __atomic_load_n(&gSeq.offerActive, __ATOMIC_ACQUIRE) != 0u,
        __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u,
        amdgpu::n1c_hung());
    if (keepLateLink) {
        __atomic_store_n(&gSeq.lateLinkOpen, 1u, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&gSeq.lateLinkOpen, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gSeq.offerActive, 0u, __ATOMIC_RELEASE);
        garnet_accel_link::withdraw_offer(d);
    }
    const bool wonRelease = garnetboot::release_once(&gSeq.holdHeld);
    TimingsSnap snap {};
    if (gSeq.lock) {
        IOLockLock(gSeq.lock);
        if (expectedGen != 0ull && !gen_current(expectedGen)) {
            IOLockUnlock(gSeq.lock);
            return;
        }
        if (wonRelease || gSeq.state == garnetboot::State::Holding || gSeq.state == garnetboot::State::Linking) {
            set_state_locked(finalState, finalReason);
            gSeq.msHold = elapsed_ms_since(gSeq.tHoldStartNs);
        }
        snap.state    = gSeq.state;
        snap.reason   = gSeq.reason;
        snap.msReady  = gSeq.msReady;
        snap.msFbPeer = gSeq.msFbPeer;
        snap.msAgdc   = gSeq.msAgdc;
        snap.msMatch  = gSeq.msMatch;
        snap.msArm    = gSeq.msArm;
        snap.msHold   = gSeq.msHold;
        snap.pipes    = gSeq.pipes;
        snap.agdcStatus      = gSeq.agdcStatus;
        snap.agdcStatusValid = gSeq.agdcStatusValid;
        IOLockWakeup(gSeq.lock, &gSeq.wakeEvent, false);
        IOLockUnlock(gSeq.lock);
    } else {
        snap.state = finalState;
        snap.reason = finalReason;
    }
    publish_status(d, snap);
    if (wonRelease) {
        if (snap.state != garnetboot::State::Armed) {
            __atomic_store_n(&gSeq.accelUnavailable, 1u, __ATOMIC_RELEASE);
            garnet_primary_fb_notify_accel_unavailable(d);
            garnet_display_nub_notify_accel_unavailable(d);
        }
        if (d) {
            d->adjustBusy(-1);
            BTLOG("state=%s reason=%s msReady=%llu msFbPeer=%llu msAgdc=%llu msMatch=%llu msArm=%llu msHold=%llu pipes=%u",
                  garnetboot::state_token(snap.state), garnetboot::reason_token(snap.reason),
                  (unsigned long long)snap.msReady, (unsigned long long)snap.msFbPeer,
                  (unsigned long long)snap.msAgdc, (unsigned long long)snap.msMatch,
                  (unsigned long long)snap.msArm, (unsigned long long)snap.msHold,
                  (unsigned)snap.pipes);
        }
    }
}

void cap_timer_action(OSObject *, IOTimerEventSource *) {
    CapTimer *c = __atomic_load_n(&gActiveCap, __ATOMIC_ACQUIRE);
    if (c && c->driver && gen_current(c->gen)) {
        // Release only if still held; otherwise the boot thread or cancel already released.
        if (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) != 0u) {
            finish_hold(c->driver, garnetboot::State::Failed, garnetboot::Reason::HoldTimeout, c->gen);
        }
    }
}

bool stopped_or_capped(uint64_t gen = 0ull) {
    if (gen != 0ull && !gen_current(gen)) return true;
    if (__atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u) return true;
    if (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u) return true;
    return false;
}

uint32_t bounded_wait_ms(uint32_t stepMs) {
    const uint64_t elapsed = elapsed_ms_since(gSeq.tHoldStartNs);
    if (garnetboot::step_fits_cap(elapsed, stepMs, kActiveHoldCapMs)) return stepMs;
    if (elapsed >= static_cast<uint64_t>(kActiveHoldCapMs)) return 0u;
    return static_cast<uint32_t>(static_cast<uint64_t>(kActiveHoldCapMs) - elapsed);
}

// Event-driven wait for primary framebuffer registration; woken immediately by
// garnet_boot_on_primary_fb_ready(), cap_timer_action(), or garnet_boot_cancel().
// If IOPCIDevice async matching was coalesced while another driver was starting,
// nudge pci->registerService(kIOServiceAsynchronous) on exponential backoff.
bool wait_primary_fb_peer(uint64_t gen) {
    uint32_t attempt = 0u;
    for (;;) {
        if (stopped_or_capped(gen)) return false;
        const uint32_t seq = __atomic_load_n(&gSeq.primaryFbSeq, __ATOMIC_ACQUIRE);
        IOService *fb = nullptr;
        if (rdna4_display_primary(&fb)) {
            if (fb) fb->release();
            return true;
        }
        if (fb) fb->release();
        const uint32_t waitMs = garnetboot::rematch_backoff_ms(attempt);
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(waitMs, kMillisecondScale, &deadline);
        wait_result_t wr = THREAD_AWAKENED;
        IOLockLock(gSeq.lock);
        if (!stopped_or_capped(gen) &&
            __atomic_load_n(&gSeq.primaryFbSeq, __ATOMIC_ACQUIRE) == seq) {
            wr = IOLockSleepDeadline(gSeq.lock, &gSeq.wakeEvent, deadline, THREAD_UNINT);
        }
        IOLockUnlock(gSeq.lock);
        if (wr == THREAD_TIMED_OUT && !stopped_or_capped(gen)) {
            ++attempt;
            if (IOService *pci = garnet_driver_pci()) {
                pci->registerService(kIOServiceAsynchronous);
            }
        }
    }
}

bool wrangler_publish_cb(void *, void *, IOService *, IONotifier *) {
    if (!gSeq.lock || __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u) return true;
    IOLockLock(gSeq.lock);
    if (__atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) == 0u) {
        gSeq.wranglerReady = 1u;
        IOLockWakeup(gSeq.lock, &gSeq.wakeEvent, false);
    }
    IOLockUnlock(gSeq.lock);
    return true;
}

// Event-driven wait for AppleGPUWrangler publication via IOKit matching notification,
// bounded by kWranglerAgdcCapMs so missing Wrangler degrades cleanly and still offers Metal.
bool wait_wrangler(uint64_t gen) {
    if (stopped_or_capped(gen)) return false;
    const uint32_t budgetMs = bounded_wait_ms(garnetboot::kWranglerAgdcCapMs);
    if (budgetMs == 0u) return false;

    IOLockLock(gSeq.lock);
    gSeq.wranglerReady = 0u;
    IOLockUnlock(gSeq.lock);

    OSDictionary *m = IOService::serviceMatching("AppleGPUWrangler");
    if (!m) return false;
    IONotifier *notifier = IOService::addMatchingNotification(
        gIOPublishNotification, m, &wrangler_publish_cb, nullptr, nullptr, 0);
    m->release();
    if (!notifier) return false;

    AbsoluteTime deadline = 0;
    clock_interval_to_deadline(budgetMs, kMillisecondScale, &deadline);

    bool ok = false;
    IOLockLock(gSeq.lock);
    if (gSeq.wranglerReady == 0u && !stopped_or_capped(gen)) {
        gSeq.wranglerNotifier = notifier;
        while (gSeq.wranglerReady == 0u && !stopped_or_capped(gen)) {
            const wait_result_t wr =
                IOLockSleepDeadline(gSeq.lock, &gSeq.wakeEvent, deadline, THREAD_UNINT);
            if (wr == THREAD_TIMED_OUT) break;
        }
    } else {
        gSeq.wranglerNotifier = notifier;
    }
    ok = (gSeq.wranglerReady != 0u) && !stopped_or_capped(gen);
    IOLockUnlock(gSeq.lock);

    remove_wrangler_notifier();
    return ok;
}

// Event-driven wait for GarnetAccelerator::start() completion; woken immediately by
// garnet_boot_on_accel_started(), cap_timer_action(), or garnet_boot_cancel().
// Uses bounded exponential-backoff rematch nudges so a coalesced/dropped async
// IOPCIDevice matching pass recovers within 500 ms instead of sleeping until cap.
bool wait_accel_done(GarnetDriver *d, uint64_t gen, bool *outOk) {
    uint32_t attempt = 0u;
    for (;;) {
        IOLockLock(gSeq.lock);
        if (gSeq.accelDone != 0u || stopped_or_capped(gen)) {
            const bool done = (gSeq.accelDone != 0u) && gen_current(gen);
            if (done && outOk) *outOk = (gSeq.accelOk != 0u);
            IOLockUnlock(gSeq.lock);
            return done;
        }
        const uint32_t waitMs = garnetboot::rematch_backoff_ms(attempt);
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(waitMs, kMillisecondScale, &deadline);
        const wait_result_t wr =
            IOLockSleepDeadline(gSeq.lock, &gSeq.wakeEvent, deadline, THREAD_UNINT);
        const bool done = (gSeq.accelDone != 0u) && gen_current(gen);
        if (done) {
            if (outOk) *outOk = (gSeq.accelOk != 0u);
            IOLockUnlock(gSeq.lock);
            return true;
        }
        IOLockUnlock(gSeq.lock);
        if (wr == THREAD_TIMED_OUT && !stopped_or_capped(gen)) {
            ++attempt;
            BTLOG("accel rematch nudge #%u after %u ms", (unsigned)attempt, (unsigned)waitMs);
            (void)OSKextLoadKextWithIdentifier(kAccelBundleId);
            garnet_accel_link::rematch(d);
        }
    }
}

// Holds acceleration back until the boot-failure count is known. Runs on the boot thread with no
// lock held, so matching and the primary display go on; WindowServer is still waiting for the
// busy hold, which ends this wait at the latest.
bool wait_watchdog_gate(GarnetDriver *d, uint64_t gen, garnetboot::Reason *outReason) {
    const uint64_t tGate = now_ns();
    const uint32_t budgetMs = bounded_wait_ms(kWatchdogGateBudgetMs);
    for (;;) {
        const uint32_t waitedMs = static_cast<uint32_t>(elapsed_ms_since(tGate));
        const WatchdogAccelGate gate = garnet_watchdog_accel_gate_poll(d, waitedMs, budgetMs);
        if (gate == WatchdogAccelGate::Open) return true;
        if (gate != WatchdogAccelGate::Pending) {
            *outReason = (gate == WatchdogAccelGate::Parked) ? garnetboot::Reason::WatchdogParked
                                                             : garnetboot::Reason::WatchdogUnreadable;
            return false;
        }
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(garnet_watchdog_gate_poll_ms(waitedMs), kMillisecondScale, &deadline);
        IOLockLock(gSeq.lock);
        const bool stop = !gen_current(gen) || __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u;
        if (!stop) (void)IOLockSleepDeadline(gSeq.lock, &gSeq.wakeEvent, deadline, THREAD_UNINT);
        IOLockUnlock(gSeq.lock);
        if (stop) {
            *outReason = garnetboot::Reason::Stopped;
            return false;
        }
    }
}

garnetboot::Pre read_precheck(GarnetDriver *d) {
    garnetboot::Pre p {};
    uint32_t mv = 0, av = 0, m6v = 0;
    const bool mp = PE_parse_boot_argn("garnet-metal", &mv, sizeof(mv));
    const bool ap = PE_parse_boot_argn("garnet-aux", &av, sizeof(av));
    const bool m6p = PE_parse_boot_argn("garnet-m6", &m6v, sizeof(m6v));
    const amdgpu::BringupContext *ctx = d ? d->bringupContext() : nullptr;
    const amdgpu::NativeS1bState &s1b = amdgpu::native_s1b_state();
    p.metalOn   = garnetboot::on_unless_zero(mp, mv);
    p.stageFull = ctx != nullptr && ctx->reached >= amdgpu::BringupStage::ComputeDispatch;
    p.s1bOk     = (s1b.gate == rdna4native::kGateOn) && s1b.ran && s1b.positivePass && !s1b.stopped;
    p.hung      = amdgpu::n1c_hung();
    p.auxOn     = garnetboot::on_unless_zero(ap, av);
    p.dispNub   = GarnetDisplayNub::anyPublished();
    p.m6        = garnetboot::m6_preboot_override(m6p, m6v);
    return p;
}

void boot_thread_main(void *arg, wait_result_t) {
    BootThreadArgs *bta = static_cast<BootThreadArgs *>(arg);
    GarnetDriver *d = bta ? bta->driver : nullptr;
    const uint64_t gen = bta ? bta->gen : 0ull;
    if (bta) IOFree(bta, sizeof(BootThreadArgs));

    garnetboot::State finalState = garnetboot::State::Failed;
    garnetboot::Reason finalReason = garnetboot::Reason::AccelTimeout;
    const bool dispOn = garnetboot::display_boot_enabled(
        rdna4disp_latched_on(),
        d && d->hasConsoleFramebuffer(),
        d && d->hasDisplayCandidate());
    if (gen_current(gen)) {
        __atomic_store_n(&gSeq.dispOn, dispOn ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gSeq.dispDegraded, 0u, __ATOMIC_RELEASE);
    }
    bool primaryFbReady = false;
    bool agdcDegraded = false;
    garnetboot::Reason agdcDegradedReason = garnetboot::Reason::None;

    do {
        if (stopped_or_capped(gen)) {
            finalState = garnetboot::State::Failed;
            finalReason = (__atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u || !gen_current(gen))
                              ? garnetboot::Reason::Stopped
                              : garnetboot::Reason::HoldTimeout;
            break;
        }

        const garnetboot::Reason pre = garnetboot::precheck(read_precheck(d));
        if (pre != garnetboot::Reason::None) {
            finalState = garnetboot::State::Skipped;
            finalReason = pre;
            break;
        }

#if GARNET_BOOTKC_LATEBIND
        // Wait for deferred SystemKernelExtensions.kc late-binding before checking
        // primary framebuffer or accelerator readiness.
        {
            const uint32_t lbBudget = bounded_wait_ms(garnet_latebind::kDeferredTimeoutMs);
            garnet_latebind::LateBindStatus lbStatus = garnet_latebind::LateBindStatus::kDisabled;
            const bool settled = lbBudget > 0u && garnet_latebind::wait_until_settled(lbBudget, &lbStatus);
            if (__atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u || !gen_current(gen)) {
                finalState = garnetboot::State::Failed;
                finalReason = garnetboot::Reason::Stopped;
                break;
            }
            if (!settled || lbStatus != garnet_latebind::LateBindStatus::kOk) {
                BTLOG("bootkc late-bind did not arm (settled=%u status=%s)",
                      settled ? 1u : 0u, garnet_latebind::status_name(lbStatus));
                finalState = garnetboot::State::Failed;
                finalReason = (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u)
                                  ? garnetboot::Reason::HoldTimeout
                                  : garnetboot::Reason::NoFramebuffer;
                break;
            }
            BTLOG("bootkc late-bind armed (elapsed=%llu ms); waiting for primary FB before accel link",
                  (unsigned long long)elapsed_ms_since(gSeq.tHoldStartNs));
            if (stopped_or_capped(gen)) {
                finalState = garnetboot::State::Failed;
                finalReason = (__atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u || !gen_current(gen))
                                  ? garnetboot::Reason::Stopped
                                  : garnetboot::Reason::HoldTimeout;
                break;
            }
        }
#endif
        if (dispOn) {
            const uint64_t tFb = now_ns();
            const bool fbOk = wait_primary_fb_peer(gen);
            if (gen_current(gen)) {
                IOLockLock(gSeq.lock);
                if (gen_current(gen)) gSeq.msFbPeer = elapsed_ms_since(tFb);
                IOLockUnlock(gSeq.lock);
            }
            if (!fbOk || stopped_or_capped(gen)) {
                finalState = garnetboot::State::Failed;
                finalReason = (__atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u || !gen_current(gen))
                                  ? garnetboot::Reason::Stopped
                                  : (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u
                                         ? garnetboot::Reason::HoldTimeout
                                         : garnetboot::Reason::NoFramebuffer);
                break;
            }
            primaryFbReady = true;
#if GARNET_BOOTKC_LATEBIND
            const uint32_t postFbCap = garnetboot::rearm_match_timeout_ms(
                elapsed_ms_since(gSeq.tHoldStartNs), kActiveHoldCapMs, garnetboot::kBootKcMatchBudgetMs);
            rearm_cap_timer(postFbCap);
#endif
        }

        // The primary framebuffer is up, so a parked boot still has a desktop. Everything below
        // (AGDC, secondary displays, the accelerator offer) needs the watchdog's permission.
        garnetboot::Reason gateReason = garnetboot::Reason::None;
        if (!wait_watchdog_gate(d, gen, &gateReason)) {
            finalState = (gateReason == garnetboot::Reason::Stopped) ? garnetboot::State::Failed
                                                                     : garnetboot::State::Skipped;
            finalReason = gateReason;
            break;
        }

        if (dispOn) {
            const uint64_t tAgdc = now_ns();
            const bool wrOk = wait_wrangler(gen);
            if (!wrOk) {
                if (gen_current(gen)) {
                    IOLockLock(gSeq.lock);
                    if (gen_current(gen)) gSeq.msAgdc = elapsed_ms_since(tAgdc);
                    IOLockUnlock(gSeq.lock);
                }
                const bool cancelled = (__atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u) || !gen_current(gen);
                if (cancelled || !garnetboot::should_degrade_offer_on_agdc_failure(
                                     garnetboot::Reason::NoWrangler, cancelled, amdgpu::n1c_hung())) {
                    finalState = garnetboot::State::Failed;
                    finalReason = cancelled ? garnetboot::Reason::Stopped : garnetboot::Reason::NoWrangler;
                    break;
                }
                BTLOG("AppleGPUWrangler unavailable after %llu ms — degrading display state and continuing accel offer",
                      (unsigned long long)elapsed_ms_since(tAgdc));
                agdcDegraded = true;
                agdcDegradedReason = garnetboot::Reason::NoWrangler;
                __atomic_store_n(&gSeq.dispDegraded, 1u, __ATOMIC_RELEASE);
                if (d) d->setProperty("Garnet,DisplayDegraded", kOSBooleanTrue);
            } else {
                uint64_t agdcOut[13] = { 0 };
                uint32_t agdcSt = rdna4_agdc_native_control(1ull, agdcOut, 13u);
                bool agdcKextRequested = false;
                bool familyKextRequested = false;
                bool accelFallbackRequested = false;
                uint32_t agdcAttempt = 0u;
                while (garnetboot::agdc_status_transient(agdcSt) && !stopped_or_capped(gen)) {
                    if (elapsed_ms_since(tAgdc) >= garnetboot::kWranglerAgdcCapMs) break;
                    if (agdcSt == rdna4agdc::kNoAgdc && !agdcKextRequested) {
                        agdcKextRequested = true;
                        const OSReturn arc = OSKextLoadKextWithIdentifier("com.apple.AppleGraphicsDeviceControl");
                        BTLOG("KPI AGDC load -> %#x", (unsigned)arc);
                    } else if (agdcSt == rdna4agdc::kNoFamily && !familyKextRequested) {
                        familyKextRequested = true;
                        const OSReturn frc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAcceleratorFamily2");
                        BTLOG("KPI family load for AGDC -> %#x", (unsigned)frc);
                    } else if (agdcSt == rdna4agdc::kNoFamily && !accelFallbackRequested && agdcAttempt >= 1u) {
                        accelFallbackRequested = true;
                        const OSReturn arc = OSKextLoadKextWithIdentifier(kAccelBundleId);
                        BTLOG("KPI accel load for AGDC -> %#x", (unsigned)arc);
                    }
                    if (stopped_or_capped(gen)) break;
                    const uint32_t waitMs = bounded_wait_ms(garnetboot::agdc_retry_delay_ms(agdcAttempt));
                    if (waitMs == 0u) break;
                    AbsoluteTime deadline = 0;
                    clock_interval_to_deadline(waitMs, kMillisecondScale, &deadline);
                    IOLockLock(gSeq.lock);
                    if (!stopped_or_capped(gen)) {
                        (void)IOLockSleepDeadline(gSeq.lock, &gSeq.wakeEvent, deadline, THREAD_UNINT);
                    }
                    IOLockUnlock(gSeq.lock);
                    if (stopped_or_capped(gen)) break;
                    ++agdcAttempt;
                    agdcSt = rdna4_agdc_native_control(1ull, agdcOut, 13u);
                }
                if (gen_current(gen)) {
                    IOLockLock(gSeq.lock);
                    if (gen_current(gen)) {
                        gSeq.msAgdc = elapsed_ms_since(tAgdc);
                        gSeq.agdcStatus = agdcSt;
                        gSeq.agdcStatusValid = 1u;
                    }
                    IOLockUnlock(gSeq.lock);
                }
                if (d && gen_current(gen)) {
                    d->setProperty("Garnet,AgdcStatus", rdna4agdc::status_name(agdcSt));
                    d->setProperty("Garnet,AgdcStatusCode", static_cast<unsigned long long>(agdcSt), 32u);
                }
                if (agdcAttempt > 0u && (agdcSt == rdna4agdc::kPublished || agdcSt == rdna4agdc::kAlready)) {
                    BTLOG("AGDC published after %u retry(s) (%llu ms)",
                          (unsigned)agdcAttempt, (unsigned long long)elapsed_ms_since(tAgdc));
                }
                if (agdcSt != rdna4agdc::kPublished && agdcSt != rdna4agdc::kAlready) {
                    const bool cancelled = (__atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u) || !gen_current(gen);
                    if (cancelled || !garnetboot::should_degrade_offer_on_agdc_failure(
                                         garnetboot::Reason::Agdc, cancelled, amdgpu::n1c_hung())) {
                        finalState = garnetboot::State::Failed;
                        finalReason = cancelled ? garnetboot::Reason::Stopped : garnetboot::Reason::Agdc;
                        break;
                    }
                    BTLOG("AGDC publish degraded (status %u %s after %u retry(s)) — continuing accel offer",
                          (unsigned)agdcSt, rdna4agdc::status_name(agdcSt), (unsigned)agdcAttempt);
                    agdcDegraded = true;
                    agdcDegradedReason = garnetboot::Reason::Agdc;
                    __atomic_store_n(&gSeq.dispDegraded, 1u, __ATOMIC_RELEASE);
                    if (d) d->setProperty("Garnet,DisplayDegraded", kOSBooleanTrue);
                }
            }
        }

        if (!gen_current(gen) || __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u) {
            finalState = garnetboot::State::Failed;
            finalReason = garnetboot::Reason::Stopped;
            break;
        }

        // If the outer hold cap already tripped during Wrangler/AGDC degradation, still open
        // the accel offer and lateLinkOpen so GarnetAccelerator can bind asynchronously.
        if (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u) {
            if (agdcDegraded && !amdgpu::n1c_hung()) {
                __atomic_store_n(&gSeq.offerActive, 1u, __ATOMIC_RELEASE);
                __atomic_store_n(&gSeq.lateLinkOpen, 1u, __ATOMIC_RELEASE);
                if (garnet_accel_link::offer(d) == kIOReturnSuccess) {
                    (void)OSKextLoadKextWithIdentifier(kAccelBundleId);
                } else {
                    __atomic_store_n(&gSeq.offerActive, 0u, __ATOMIC_RELEASE);
                    __atomic_store_n(&gSeq.lateLinkOpen, 0u, __ATOMIC_RELEASE);
                }
                finalState = garnetboot::State::Failed;
                finalReason = agdcDegradedReason;
            } else {
                finalState = garnetboot::State::Failed;
                finalReason = garnetboot::Reason::HoldTimeout;
            }
            break;
        }

        // Open linking window and trigger async matching on the IOPCIDevice.
        const uint64_t tMatch = now_ns();
        IOLockLock(gSeq.lock);
        if (gen_current(gen) && gSeq.cancelReq == 0u && __atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) != 0u) {
            set_state_locked(garnetboot::State::Linking, garnetboot::Reason::None);
        }
        IOLockUnlock(gSeq.lock);

        if (!garnet_boot_linking()) {
            finalState = garnetboot::State::Failed;
            finalReason = (__atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u || !gen_current(gen))
                              ? garnetboot::Reason::Stopped
                              : (agdcDegraded ? agdcDegradedReason : garnetboot::Reason::HoldTimeout);
            break;
        }

        // Pre-create persistent secondary GarnetDisplayNub slots BEFORE GarnetAccel
        // loads and before WindowServer queries AGDC 0x980, so CoreDisplay sees
        // the complete framebuffer table at boot and runtime hotplug works in place.
        if (d && dispOn && primaryFbReady && !stopped_or_capped(gen)) {
            rdna4dcn::autoPreparePersistentSlots(d);
        }

        // Open offer BEFORE demand-loading org.garnet.accel so the very first
        // GarnetAccelerator::probe() sees GARNET_METAL_LINK_PROPERTY + Linking.
        __atomic_store_n(&gSeq.offerActive, 1u, __ATOMIC_RELEASE);
        const IOReturn offerRc = garnet_accel_link::offer(d);
        if (offerRc != kIOReturnSuccess) {
            __atomic_store_n(&gSeq.offerActive, 0u, __ATOMIC_RELEASE);
            finalState = garnetboot::State::Failed;
            finalReason = agdcDegraded ? agdcDegradedReason : garnetboot::Reason::AccelTimeout;
            break;
        }
        if (!stopped_or_capped(gen)) {
            const OSReturn lrc = OSKextLoadKextWithIdentifier(kAccelBundleId);
            if (lrc != kOSReturnSuccess) {
                BTLOG("KPI kext load for %s -> %#x", kAccelBundleId, (unsigned)lrc);
            }
        }

        bool accelOk = false;
        const bool done = wait_accel_done(d, gen, &accelOk);

        garnetboot::Reason preReason = garnetboot::Reason::None;
        if (gen_current(gen)) {
            IOLockLock(gSeq.lock);
            if (gen_current(gen)) {
                gSeq.msMatch = elapsed_ms_since(tMatch);
                preReason = gSeq.preRegReason;
            }
            IOLockUnlock(gSeq.lock);
        }

        if (done && accelOk) {
            finalState = garnetboot::terminal_ready_state(dispOn && !agdcDegraded);
            finalReason = agdcDegraded ? agdcDegradedReason : garnetboot::Reason::None;
        } else if (!gen_current(gen) || __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u) {
            finalState = garnetboot::State::Failed;
            finalReason = garnetboot::Reason::Stopped;
        } else if (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u) {
            finalState = garnetboot::State::Failed;
            finalReason = agdcDegraded ? agdcDegradedReason : garnetboot::Reason::HoldTimeout;
        } else if (done && preReason != garnetboot::Reason::None) {
            finalState = garnetboot::State::Failed;
            finalReason = preReason;
        } else {
            finalState = garnetboot::State::Failed;
            finalReason = agdcDegraded ? agdcDegradedReason : garnetboot::Reason::AccelTimeout;
        }
    } while (false);

    if (gen_current(gen)) {
        finish_hold(d, finalState, finalReason, gen);
        disarm_cap();

        // Trigger bounded non-blocking automatic secondary display bringup whenever the
        // primary display is ready and GPU is healthy, even if GarnetAccel timed out or
        // was disabled (default ON; inert when garnet-dual-display=0).
        if (d && dispOn && !primaryFbReady &&
            __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) == 0u) {
            IOService *fb = nullptr;
            if (rdna4_display_primary(&fb)) {
                primaryFbReady = true;
            }
            if (fb) fb->release();
        }
        if (d && garnetboot::should_bringup_secondary(
                     dispOn, primaryFbReady,
                     __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u,
                     amdgpu::n1c_hung(), finalState, finalReason)) {
            rdna4dcn::autoBringupSecondary(d);
        }
    }

    IOLockLock(gSeq.lock);
    if (gSeq.runningGen == gen) {
        gSeq.threadRunning = 0u;
        IOLockWakeup(gSeq.lock, &gSeq.doneEvent, false);
    }
    IOLockUnlock(gSeq.lock);

    if (d) d->release();
}

} // namespace

void garnet_boot_hold(GarnetDriver *d) {
    if (!d) return;
    ensure_lock();
    if (!gSeq.lock) return;

    const uint64_t t0 = now_ns();
    uint64_t curGen = 0ull;
    IOLockLock(gSeq.lock);
    // Monotonic generation bump fences any prior stranded boot thread from mutating gSeq.
    curGen = __atomic_add_fetch(&gSeq.generation, 1ull, __ATOMIC_ACQ_REL);
    if (curGen == 0ull) curGen = __atomic_add_fetch(&gSeq.generation, 1ull, __ATOMIC_ACQ_REL);
    if (gSeq.threadRunning != 0u) {
        BTLOG("hold: prior boot thread (gen=%llu) still draining; fenced by gen=%llu",
              (unsigned long long)gSeq.runningGen, (unsigned long long)curGen);
        gSeq.threadRunning = 0u;
    }
    gSeq.tHoldStartNs = t0;
    gSeq.msReady = 0;
    gSeq.msFbPeer = 0;
    gSeq.msAgdc = 0;
    gSeq.msMatch = 0;
    gSeq.msArm = 0;
    gSeq.msHold = 0;
    gSeq.pipes = 0;
    gSeq.agdcStatus = 0;
    gSeq.agdcStatusValid = 0;
    gSeq.wranglerReady = 0;
    gSeq.accelDone = 0;
    gSeq.accelOk = 0;
    gSeq.preRegReason = garnetboot::Reason::None;
    gSeq.wranglerNotifier = nullptr;
    __atomic_store_n(&gSeq.cancelReq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSeq.lateLinkOpen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSeq.offerActive, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSeq.dispOn, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSeq.dispDegraded, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSeq.accelUnavailable, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSeq.holdHeld, 1u, __ATOMIC_RELEASE);
    set_state_locked(garnetboot::State::Holding, garnetboot::Reason::None);
    IOLockUnlock(gSeq.lock);

    rdna4dcn::autoSecondaryResetStop();

    d->setProperty("Garnet,BootState", garnetboot::state_token(garnetboot::State::Holding));
    d->setProperty("Garnet,BootReason", garnetboot::reason_token(garnetboot::Reason::None));
    d->adjustBusy(1);

    CapTimer *c = static_cast<CapTimer *>(IOMalloc(sizeof(CapTimer)));
    if (c) {
        bzero(c, sizeof(CapTimer));
        c->gen = curGen;
        c->workLoop = IOWorkLoop::workLoop();
        if (c->workLoop) {
            c->timer = IOTimerEventSource::timerEventSource(c->workLoop, &cap_timer_action);
        }
        if (!c->workLoop || !c->timer || c->workLoop->addEventSource(c->timer) != kIOReturnSuccess) {
            if (c->timer) { c->timer->release(); c->timer = nullptr; }
            if (c->workLoop) { c->workLoop->release(); c->workLoop = nullptr; }
            IOFree(c, sizeof(CapTimer));
            c = nullptr;
        } else {
            d->retain();
            c->driver = d;
        }
    }
    if (!c) {
        BTLOG("failed to allocate %u ms hold cap timer; releasing busy hold immediately", (unsigned)kActiveHoldCapMs);
        finish_hold(d, garnetboot::State::Failed, garnetboot::Reason::HoldTimeout, curGen);
        return;
    }

    IOLockLock(gSeq.lock);
    gSeq.cap = c;
    IOLockUnlock(gSeq.lock);

    __atomic_store_n(&gActiveCap, c, __ATOMIC_RELEASE);
    c->timer->enable();
    (void)c->timer->setTimeoutMS(kActiveHoldCapMs);
}

void garnet_boot_run(GarnetDriver *d) {
    if (!d || !gSeq.lock) return;
    if (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) == 0u) return;

    const uint64_t tRun = now_ns();
    uint64_t curGen = 0ull;
    IOLockLock(gSeq.lock);
    curGen = __atomic_load_n(&gSeq.generation, __ATOMIC_ACQUIRE);
    gSeq.tHoldStartNs = tRun;
    gSeq.msReady = tRun / 1000000ull;
    gSeq.runningGen = curGen;
    gSeq.threadRunning = 1u;
    IOLockUnlock(gSeq.lock);

    // Re-arm the cap timer after runStages() finishes so GPU bringup time does
    // not starve BootKC late-bind or GarnetAccel matching.
    rearm_cap_timer(kActiveHoldCapMs);

    BootThreadArgs *bta = static_cast<BootThreadArgs *>(IOMalloc(sizeof(BootThreadArgs)));
    if (!bta) {
        IOLockLock(gSeq.lock);
        if (gSeq.runningGen == curGen) gSeq.threadRunning = 0u;
        IOLockUnlock(gSeq.lock);
        BTLOG("BootThreadArgs allocation failed; releasing busy hold");
        finish_hold(d, garnetboot::State::Failed, garnetboot::Reason::Stopped, curGen);
        disarm_cap();
        return;
    }
    d->retain();   // owned by boot_thread_main until exit
    bta->driver = d;
    bta->gen = curGen;

    thread_t th = nullptr;
    const kern_return_t kr = kernel_thread_start(&boot_thread_main, bta, &th);
    if (kr != KERN_SUCCESS) {
        IOFree(bta, sizeof(BootThreadArgs));
        IOLockLock(gSeq.lock);
        if (gSeq.runningGen == curGen) gSeq.threadRunning = 0u;
        IOLockUnlock(gSeq.lock);
        BTLOG("kernel_thread_start failed (%#x); releasing busy hold", (unsigned)kr);
        finish_hold(d, garnetboot::State::Failed, garnetboot::Reason::Stopped, curGen);
        disarm_cap();
        d->release();
        return;
    }
    thread_deallocate(th);
}

void garnet_boot_cancel(GarnetDriver *d, bool forSystemShutdown) {
    __atomic_store_n(&gSeq.cancelReq, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSeq.lateLinkOpen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSeq.offerActive, 0u, __ATOMIC_RELEASE);
    garnet_accel_link::withdraw_offer(d);

    if (!gSeq.lock) {
        __atomic_store_n(&gSeq.accelUnavailable, 1u, __ATOMIC_RELEASE);
        if (!forSystemShutdown) {
            garnet_primary_fb_notify_accel_unavailable(d);
            garnet_display_nub_notify_accel_unavailable(d);
            rdna4dcn::autoSecondaryShutdown();
        }
        return;
    }

    IOLockLock(gSeq.lock);
    IOLockWakeup(gSeq.lock, &gSeq.wakeEvent, false);
    if (gSeq.threadRunning != 0u) {
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(kCancelWaitMs, kMillisecondScale, &deadline);
        while (gSeq.threadRunning != 0u) {
            const int wr = IOLockSleepDeadline(gSeq.lock, &gSeq.doneEvent, deadline, THREAD_UNINT);
            if (wr == THREAD_TIMED_OUT) break;
        }
    }
    const bool stranded = (gSeq.threadRunning != 0u);
    if (stranded) {
        uint64_t nextGen = __atomic_add_fetch(&gSeq.generation, 1ull, __ATOMIC_ACQ_REL);
        if (nextGen == 0ull) nextGen = __atomic_add_fetch(&gSeq.generation, 1ull, __ATOMIC_ACQ_REL);
        BTLOG("cancel: boot thread (gen=%llu) outlived %u ms wait; fenced by gen=%llu",
              (unsigned long long)gSeq.runningGen, (unsigned)kCancelWaitMs,
              (unsigned long long)nextGen);
    }
    IOLockUnlock(gSeq.lock);

    // Ensure any pending AppleGPUWrangler IONotifier is removed even if boot_thread_main timed out.
    remove_wrangler_notifier();

    if (__atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) != 0u) {
        finish_hold(d, garnetboot::State::Failed, garnetboot::Reason::Stopped);
    } else if (!forSystemShutdown &&
               static_cast<garnetboot::State>(__atomic_load_n(&gSeq.stateAtomic, __ATOMIC_ACQUIRE)) !=
                   garnetboot::State::Armed &&
               __atomic_load_n(&gSeq.accelUnavailable, __ATOMIC_ACQUIRE) == 0u) {
        __atomic_store_n(&gSeq.accelUnavailable, 1u, __ATOMIC_RELEASE);
        garnet_primary_fb_notify_accel_unavailable(d);
        garnet_display_nub_notify_accel_unavailable(d);
    }
    disarm_cap();
    if (!forSystemShutdown) {
        rdna4dcn::autoSecondaryShutdown();
    }
}

bool garnet_boot_linking(void) {
    const auto s = static_cast<garnetboot::State>(__atomic_load_n(&gSeq.stateAtomic, __ATOMIC_ACQUIRE));
    const bool held = __atomic_load_n(&gSeq.holdHeld, __ATOMIC_ACQUIRE) != 0u;
    const bool lateOpen = __atomic_load_n(&gSeq.lateLinkOpen, __ATOMIC_ACQUIRE) != 0u;
    const bool cancelled = __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u;
    return garnet_watchdog_accel_gate_open() &&
           garnetboot::link_admits_late(s, held, lateOpen, cancelled, amdgpu::n1c_hung());
}

bool garnet_boot_accel_unavailable(void) {
    return __atomic_load_n(&gSeq.accelUnavailable, __ATOMIC_ACQUIRE) != 0u;
}

bool garnet_boot_display_degraded(void) {
    return __atomic_load_n(&gSeq.dispDegraded, __ATOMIC_ACQUIRE) != 0u;
}

bool garnet_boot_display_active(const GarnetDriver *d) {
    if (!d) return false;
    if (garnet_boot_display_degraded()) return false;
    return garnetboot::display_boot_enabled(
        rdna4disp_latched_on(),
        d->hasConsoleFramebuffer(),
        d->hasDisplayCandidate());
}

void garnet_boot_on_primary_fb_ready(void) {
    __atomic_add_fetch(&gSeq.primaryFbSeq, 1u, __ATOMIC_RELEASE);
    if (!gSeq.lock) return;
    IOLockLock(gSeq.lock);
    IOLockWakeup(gSeq.lock, &gSeq.wakeEvent, false);
    IOLockUnlock(gSeq.lock);
}

void garnet_boot_note_hpd_display_available(GarnetDriver *d) {
    IOService *retainedSvc = nullptr;
    GarnetDriver *drv = d;
    if (!drv) {
        retainedSvc = garnet_driver_service_retained();
        drv = OSDynamicCast(GarnetDriver, retainedSvc);
    }
    if (!drv) {
        if (retainedSvc) retainedSvc->release();
        return;
    }

    drv->noteDisplayCandidate(true);
    if (!gSeq.lock) {
        if (retainedSvc) retainedSvc->release();
        return;
    }

    bool shouldPromote = false;
    IOLockLock(gSeq.lock);
    shouldPromote = garnet_watchdog_accel_gate_open() && garnetboot::should_promote_headless_on_hpd(
        rdna4disp_latched_on(),
        __atomic_load_n(&gSeq.dispOn, __ATOMIC_ACQUIRE) != 0u,
        __atomic_load_n(&gSeq.dispDegraded, __ATOMIC_ACQUIRE) != 0u,
        __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) != 0u,
        amdgpu::n1c_hung(),
        gSeq.state);
    if (shouldPromote) {
        __atomic_store_n(&gSeq.dispOn, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gSeq.lateLinkOpen, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gSeq.offerActive, 1u, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gSeq.lock);

    if (shouldPromote) {
        drv->setProperty("Garnet,LateDisplayHpd", kOSBooleanTrue);
        uint64_t agdcOut[13] {};
        const uint32_t agdcSt = rdna4_agdc_native_control(1ull, agdcOut, 13u);
        drv->setProperty("Garnet,AgdcStatus", rdna4agdc::status_name(agdcSt));
        drv->setProperty("Garnet,AgdcStatusCode", static_cast<unsigned long long>(agdcSt), 32u);

        IOService *acc = garnet_accel_link::accelerator();
        if (acc && (agdcSt == rdna4agdc::kPublished || agdcSt == rdna4agdc::kAlready)) {
            uint64_t birthOut[13] {};
            uint32_t failStep = 0u;
            uint32_t pipes = 0u;
            const uint32_t st = rdna4disp_birth_arm(acc, birthOut, &failStep, &pipes);
            if (st == rdna4disp::kOk) {
                acc->setProperty("Garnet,DisplayActive", kOSBooleanTrue);
                TimingsSnap snap {};
                IOLockLock(gSeq.lock);
                __atomic_store_n(&gSeq.lateLinkOpen, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gSeq.offerActive, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&gSeq.accelUnavailable, 0u, __ATOMIC_RELEASE);
                gSeq.pipes = pipes;
                gSeq.agdcStatus = agdcSt;
                gSeq.agdcStatusValid = 1u;
                set_state_locked(garnetboot::State::Armed, garnetboot::Reason::None);
                snap.state = gSeq.state;
                snap.reason = gSeq.reason;
                snap.msReady = gSeq.msReady;
                snap.msFbPeer = gSeq.msFbPeer;
                snap.msAgdc = gSeq.msAgdc;
                snap.msMatch = gSeq.msMatch;
                snap.msArm = gSeq.msArm;
                snap.msHold = gSeq.msHold;
                snap.pipes = gSeq.pipes;
                snap.agdcStatus = gSeq.agdcStatus;
                snap.agdcStatusValid = gSeq.agdcStatusValid;
                IOLockUnlock(gSeq.lock);
                publish_status(drv, snap);
                garnet_primary_fb_notify_accel_available(drv);
                BTLOG("late HPD display promotion armed DisplayPipe (pipes=%u)", (unsigned)pipes);
            } else {
                BTLOG("late HPD DisplayPipe arm deferred (status=%u failStep=%u); keeping lateLinkOpen",
                      (unsigned)st, (unsigned)failStep);
            }
        } else {
            // Re-open accel offer via link_admits_late so GarnetAccelerator can bind with display active.
            if (garnet_accel_link::offer(drv) == kIOReturnSuccess) {
                (void)OSKextLoadKextWithIdentifier(kAccelBundleId);
            }
            BTLOG("late HPD display available: latched dispOn=1 + lateLinkOpen=1 (agdc=%s)",
                  rdna4agdc::status_name(agdcSt));
        }
    }

    if (retainedSvc) retainedSvc->release();
}

void garnet_boot_on_accel_started(bool ok) {
    if (!gSeq.lock) return;
    bool lateBound = false;
    TimingsSnap lateSnap {};
    IOLockLock(gSeq.lock);
    gSeq.accelOk = ok ? 1u : 0u;
    gSeq.accelDone = 1u;
    if (ok &&
        __atomic_load_n(&gSeq.lateLinkOpen, __ATOMIC_ACQUIRE) != 0u &&
        __atomic_load_n(&gSeq.cancelReq, __ATOMIC_ACQUIRE) == 0u &&
        !amdgpu::n1c_hung() &&
        (gSeq.state == garnetboot::State::Failed ||
         gSeq.state == garnetboot::State::ReadyHeadless)) {
        __atomic_store_n(&gSeq.lateLinkOpen, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gSeq.offerActive, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gSeq.accelUnavailable, 0u, __ATOMIC_RELEASE);
        const bool dispOn = (__atomic_load_n(&gSeq.dispOn, __ATOMIC_ACQUIRE) != 0u) &&
                            (__atomic_load_n(&gSeq.dispDegraded, __ATOMIC_ACQUIRE) == 0u);
        set_state_locked(garnetboot::terminal_ready_state(dispOn), garnetboot::Reason::None);
        lateSnap.state    = gSeq.state;
        lateSnap.reason   = gSeq.reason;
        lateSnap.msReady  = gSeq.msReady;
        lateSnap.msFbPeer = gSeq.msFbPeer;
        lateSnap.msAgdc   = gSeq.msAgdc;
        lateSnap.msMatch  = gSeq.msMatch;
        lateSnap.msArm    = gSeq.msArm;
        lateSnap.msHold   = gSeq.msHold;
        lateSnap.pipes    = gSeq.pipes;
        lateSnap.agdcStatus      = gSeq.agdcStatus;
        lateSnap.agdcStatusValid = gSeq.agdcStatusValid;
        lateBound = true;
    }
    IOLockWakeup(gSeq.lock, &gSeq.wakeEvent, false);
    IOLockUnlock(gSeq.lock);

    if (lateBound) {
        IOService *svc = garnet_driver_service_retained();
        GarnetDriver *drv = OSDynamicCast(GarnetDriver, svc);
        if (drv) {
            garnet_accel_link::withdraw_offer(drv);
            publish_status(drv, lateSnap);
            garnet_primary_fb_notify_accel_available(drv);
            BTLOG("late GarnetAccel bind promoted state=%s", garnetboot::state_token(lateSnap.state));
        }
        if (svc) svc->release();
    }
}

void garnet_boot_note_pre_register(garnetboot::Reason failReason, uint64_t msArm, uint32_t pipes) {
    if (!gSeq.lock) return;
    IOLockLock(gSeq.lock);
    gSeq.preRegReason = failReason;
    gSeq.msArm = msArm;
    gSeq.pipes = pipes;
    IOLockUnlock(gSeq.lock);
}
