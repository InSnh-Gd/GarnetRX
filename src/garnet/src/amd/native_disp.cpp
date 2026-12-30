// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_disp.cpp: Kernel IOAccelDisplayPipe runtime backing GarnetMetalOps
// (birth-arming adoption, +0xccf type-4 gate byte, IOAccelDisplayPipeCapabilities,
// slots 267/277/278/279, resource slot 62, prepared-descriptor cache, BAR0
// console present copy, vblank timestamping, and auto-disarm guards).

#include "native_disp.h"
#include "native_disp_flow.h"
#include "native_disp_pure.h"
#include "native_display_identity.h"
#include "native_s1c.h"
#include "amdgpu_log.h"
#include "garnet_display_vm.h"
#include "garnet_ioaccel_res.hpp"
#include "garnet_ioaccel_res_pure.h"
#include "garnet_trace_ring.hpp"
#include "garnet_trace_ring_pure.h"
#include "../GarnetAccelLink.hpp"
#include "../GarnetDisplayNub.hpp"
#include "../GarnetDriver.hpp"
#include "../GarnetDriverInternal.hpp"
#include "../GarnetPrimaryFramebuffer.hpp"
#include "../dcn/dcn.hpp"
#include "../dcn/dcn_display_pipe.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/proc.h>

#define DLOG(fmt, ...) AMDGPU_LOG("disp", fmt, ##__VA_ARGS__)

namespace {

volatile UInt32 gLatch = rdna4disp::kLatchUnset;

struct PendingFlipRestore {
    uint32_t dispIdx         { 0u };
    uint32_t otg             { 0u };
    uint32_t hubps[rdna4disp::kMaxSlotHubps] { 0u, 0u };
    uint32_t nHubps          { 0u };
    uint64_t fallbackMc      { 0ull };
    uint32_t fallbackPitchPx { 0u };
    uint32_t fallbackFmt     { 0u };
};

constexpr uint32_t kMaxDeferredFlipRel =
    rdna4disp::kMaxPipes * (rdna4disp::kMaxRetiringBos + 1u) * 4u;

// Lockless atomic state: pipe hooks run on WindowServer's transaction path.
// Leaf flipLock protects flips + deferred flip release/restore queues only.
struct State {
    volatile uint32_t factBits;
    uint64_t                   pipes[rdna4disp::kMaxPipes];
    volatile uint32_t          nPipes;
    rdna4disp::AtomicPipeFbMap pipeMap;
    volatile uint32_t          adoptBusy, adopted, armed, capsDone, shortcutOff;
    IOService        *accel;
    uint64_t          adoptedPipe;
    uint8_t          *scratch; // 16 KiB row buffer allocated once at first adopt
    volatile uint32_t scratchBusy;

    uint64_t hookCalls[4], hookHandled[4]; // slots 267 / 277 / 278 / 279
    uint64_t submitPass, submitWill, initFb, standinRelease;
    uint64_t reasons[rdna4disp::kPfCount], bytes;
    rdna4disp::Dur dur;
    uint64_t res62Calls, res62Handled, res62Unhandled, res62Shortcut, res62Refused;
    uint64_t pipeTraces, pipeTracesOurs, pipeTableFull, dmStarts, dmSubst, lastDmProvider;
    uint64_t arms, disarms, adoptTries, sourceLogged, autoDisarms, nullPipeAdopts;
    rdna4disp::Ival ivl;
    volatile uint32_t vblOff;
    uint64_t vbl[rdna4disp::kVblCount];
    uint64_t vblLastT, vblLastNext, vblLastPeriodNs, vblLastDelayNs, vblLastPeriodAbs;
    volatile uint32_t autoCause;
    rdna4disp::WsRearmState  wsRearm;
    rdna4disp::ReloadWin     reload;
    rdna4disp::ModeChangeWin modeChange;
    rdna4disp::CrashGuard    guard;
    rdna4disp::MdCache       mdc;
    IOLock                  *flipLock;
    volatile uint32_t        flipWaiters;
    volatile uint32_t        vblSeq[DCN41_NUM_PIPES];
    uint32_t                 flipWakeToken[DCN41_NUM_PIPES];
    rdna4disp::PipeFlipTable flips;
    rdna4disp::ReleaseItem   deferredRel[kMaxDeferredFlipRel];
    uint32_t                 deferredRelCount;
    PendingFlipRestore       deferredRestore[rdna4disp::kMaxPipes];
    uint32_t                 deferredRestoreCount;
    uint32_t lastAdopt;
    volatile uint32_t autoFallbackStopping;
    volatile uint32_t autoFallbackInFlight;
    volatile uint32_t autoFallbackMask;
    thread_call_t     autoFallbackCall;
    volatile uint32_t dmInModeChange;
    volatile uint64_t dmModeEpoch;
    volatile uint64_t swapCopyCount;
    volatile uint64_t validateCalls;
    volatile uint64_t validateRejects;
};

State gD {};

constexpr uint32_t kFbMaskAccelUnavail    = 1u << 1;
constexpr uint32_t kFbMaskReleaseDispFlip = 1u << 2;
constexpr uint32_t kFbMaskRefreshPipes    = 1u << 3;

IOLock *ensure_flip_lock() {
    IOLock *lk = __atomic_load_n(&gD.flipLock, __ATOMIC_ACQUIRE);
    if (lk) return lk;
    IOLock *created = IOLockAlloc();
    if (!created) return nullptr;
    if (!OSCompareAndSwapPtr(nullptr, created,
                             reinterpret_cast<void *volatile *>(&gD.flipLock))) {
        IOLockFree(created);
    }
    return __atomic_load_n(&gD.flipLock, __ATOMIC_ACQUIRE);
}

bool restore_pipe_fallback_hw(uint32_t dispIdx, uint32_t otg,
                              const uint32_t *hubps, uint32_t nHubps,
                              uint64_t fallbackMc, uint32_t fallbackPitchPx,
                              uint32_t fallbackFmt) {
    if (fallbackMc == 0ull || !hubps || nHubps == 0u) return false;
    rdna4dcn::DispPipeHwInfo hw {};
    if (rdna4dcn::dispQueryPipeHw(dispIdx, &hw)) {
        const uint64_t mc = hw.fallbackMc ? hw.fallbackMc : fallbackMc;
        const uint32_t pitchPx = hw.fallbackPitchPx ? hw.fallbackPitchPx : fallbackPitchPx;
        const uint32_t fmt = fallbackFmt ? fallbackFmt : hw.fallbackFmt;
        if (hw.ready && hw.nHubps > 0u) {
            return rdna4dcn::dispProgramFlip(dispIdx, hw.otg, hw.hubps, hw.nHubps,
                                             mc, dispIdx == 0u, pitchPx, /*isRestore=*/true,
                                             fmt, /*swapRb=*/false, /*hdr10Fp16=*/false);
        }
    }
    return rdna4dcn::dispProgramFlip(dispIdx, otg, hubps, nHubps,
                                     fallbackMc, dispIdx == 0u, fallbackPitchPx, /*isRestore=*/true,
                                     fallbackFmt, /*swapRb=*/false, /*hdr10Fp16=*/false);
}

bool wait_fallback_latched_hw(const uint32_t *hubps, uint32_t nHubps, uint64_t fallbackMc) {
    if (fallbackMc == 0ull || !hubps || nHubps == 0u) return false;
    for (uint32_t i = 0u; i < 50u; ++i) {
        bool latched = false;
        if (rdna4dcn::dispPollFlipStatusMulti(hubps, nHubps, fallbackMc, &latched, nullptr) && latched) {
            return true;
        }
        IODelay(1000u);
    }
    return false;
}

void flush_deferred_flips() {
    constexpr uint32_t kRelChunkCap = 16u;
    for (;;) {
        PendingFlipRestore rests[rdna4disp::kMaxPipes] {};
        uint32_t nRest = 0u;
        rdna4disp::ReleaseItem rels[kRelChunkCap] {};
        uint32_t nRel = 0u;
        bool moreRels = false;

        if (IOLock *lk = __atomic_load_n(&gD.flipLock, __ATOMIC_ACQUIRE)) {
            IOLockLock(lk);
            nRest = gD.deferredRestoreCount;
            if (nRest > rdna4disp::kMaxPipes) nRest = rdna4disp::kMaxPipes;
            for (uint32_t i = 0u; i < nRest; ++i) rests[i] = gD.deferredRestore[i];
            gD.deferredRestoreCount = 0u;

            uint32_t avail = gD.deferredRelCount;
            if (avail > kMaxDeferredFlipRel) avail = kMaxDeferredFlipRel;
            nRel = (avail > kRelChunkCap) ? kRelChunkCap : avail;
            for (uint32_t i = 0u; i < nRel; ++i) rels[i] = gD.deferredRel[i];
            const uint32_t rem = avail - nRel;
            for (uint32_t i = 0u; i < rem; ++i) {
                gD.deferredRel[i] = gD.deferredRel[nRel + i];
            }
            gD.deferredRelCount = rem;
            moreRels = (rem != 0u);
            IOLockUnlock(lk);
        }

        bool anyRestoreUnconfirmed = false;
        for (uint32_t i = 0u; i < nRest; ++i) {
            const uint32_t nh = (rests[i].nHubps >= 1u && rests[i].nHubps <= rdna4disp::kMaxSlotHubps)
                                    ? rests[i].nHubps
                                    : 1u;
            const bool progOk = restore_pipe_fallback_hw(rests[i].dispIdx, rests[i].otg,
                                                         rests[i].hubps, nh, rests[i].fallbackMc,
                                                         rests[i].fallbackPitchPx, rests[i].fallbackFmt);
            if (!progOk || !wait_fallback_latched_hw(rests[i].hubps, nh, rests[i].fallbackMc)) {
                anyRestoreUnconfirmed = true;
            }
        }
        for (uint32_t i = 0u; i < nRel; ++i) {
            if (rels[i].boToken != 0ull) {
                const bool lk = rels[i].leak || anyRestoreUnconfirmed;
                if (rels[i].vmMapped) {
                    amdgpu::display_vm_unmap_vram_bo(rels[i].boToken, lk);
                }
                amdgpu::ioaccel_res::release_scanout_bo(
                    reinterpret_cast<void *>(static_cast<uintptr_t>(rels[i].boToken)),
                    lk);
            }
        }
        if (!moreRels) break;
    }
}

void publish_auto_disarm_cause(uint32_t cause) {
    if (IOService *svc = garnet_driver_service_retained()) {
        svc->setProperty("Garnet,AutoDisarmCause", rdna4disp::auto_cause_name(cause));
        svc->release();
    }
}

// Asynchronous fallback worker so flush_deferred_flips(), onAccelUnavailable(), and BO pool
// releases never block irqWorkLoop (kAdHung) or IOAccelDisplayPipe's command gate.
void auto_fallback_cb(thread_call_param_t, thread_call_param_t) {
    __atomic_fetch_add(&gD.autoFallbackInFlight, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gD.autoFallbackStopping, __ATOMIC_SEQ_CST) == 0u) {
        for (;;) {
            const uint32_t mask = __atomic_exchange_n(&gD.autoFallbackMask, 0u, __ATOMIC_ACQ_REL);
            if (mask == 0u || __atomic_load_n(&gD.autoFallbackStopping, __ATOMIC_SEQ_CST) != 0u) {
                break;
            }
            if ((mask & kFbMaskReleaseDispFlip) != 0u) {
                flush_deferred_flips();
            }
            if ((mask & kFbMaskAccelUnavail) != 0u) {
                garnet_primary_fb_notify_accel_unavailable(nullptr);
                garnet_display_nub_notify_accel_unavailable(nullptr);
            }
            if ((mask & kFbMaskRefreshPipes) != 0u) {
                (void)rdna4disp_refresh_pipes();
            }
        }
    }
    __atomic_fetch_sub(&gD.autoFallbackInFlight, 1u, __ATOMIC_RELEASE);
}

void schedule_auto_fallback(uint32_t bits, bool syncFallbackAllowed) {
    if (__atomic_load_n(&gD.autoFallbackStopping, __ATOMIC_SEQ_CST) != 0u) return;
    thread_call_t call = __atomic_load_n(&gD.autoFallbackCall, __ATOMIC_ACQUIRE);
    if (!call) {
        thread_call_t created = thread_call_allocate(&auto_fallback_cb, nullptr);
        if (created &&
            !OSCompareAndSwapPtr(nullptr, created,
                                 reinterpret_cast<void *volatile *>(&gD.autoFallbackCall))) {
            (void)thread_call_free(created);
        }
        call = __atomic_load_n(&gD.autoFallbackCall, __ATOMIC_ACQUIRE);
    }
    if (!call) {
        if (syncFallbackAllowed) {
            if ((bits & kFbMaskReleaseDispFlip) != 0u) {
                flush_deferred_flips();
            }
            if ((bits & kFbMaskAccelUnavail) != 0u) {
                garnet_primary_fb_notify_accel_unavailable(nullptr);
                garnet_display_nub_notify_accel_unavailable(nullptr);
            }
        }
        return;
    }
    __atomic_fetch_or(&gD.autoFallbackMask, bits, __ATOMIC_ACQ_REL);
    (void)thread_call_enter(call);
}

bool rdy_shortcut() {
    return __atomic_load_n(&gD.shortcutOff, __ATOMIC_ACQUIRE) == 0u;
}

uint64_t disp_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

// Static stand-in memory objects returned by slot 267 (initFramebufferResource).
alignas(16) uint8_t gStandIn[rdna4disp::kMaxPipes][rdna4disp::kObjSize];
void *gStandInVt[rdna4disp::kObjVtSlots];

uint64_t standin_stub(void *) { return 0ull; }
void standin_release(void *) { __atomic_add_fetch(&gD.standinRelease, 1ull, __ATOMIC_RELAXED); }

void standin_init_vt() {
    if (__atomic_load_n(&gStandInVt[0], __ATOMIC_ACQUIRE) != nullptr) return;
    for (uint32_t i = 1u; i < rdna4disp::kObjVtSlots; ++i) {
        gStandInVt[i] = reinterpret_cast<void *>(&standin_stub);
    }
    gStandInVt[rdna4disp::kObjSlotRelease] = reinterpret_cast<void *>(&standin_release);
    __atomic_store_n(&gStandInVt[0], reinterpret_cast<void *>(&standin_stub), __ATOMIC_RELEASE);
}

uint32_t disp_index_for_pipe(uint64_t pipe) {
    return gD.pipeMap.lookup(pipe);
}

void commit_pipe_map(const rdna4disp::PipeFbMap &m) {
    gD.pipeMap.commit(m);
}

struct KernelEnv {
    rdna4disp::PipeFbMap probedMap {};
    bool syncFallbackRelease { false };
    uint32_t lastDispIdx { 0u };
    uint32_t lastOtg { 0u };
    bool lastDidPageon { false };
    bool lastUsedDcc { false };
    template <class T>
    bool rdT(uint64_t a, T *o) {
        if (!rdna4disp::kptr_ok(a)) return false;
        *o = *reinterpret_cast<volatile const T *>(static_cast<uintptr_t>(a));
        return true;
    }
    template <class T>
    bool wrT(uint64_t a, T v) {
        if (!rdna4disp::kptr_ok(a)) return false;
        *reinterpret_cast<volatile T *>(static_cast<uintptr_t>(a)) = v;
        return true;
    }

    bool rd8(uint64_t a, uint8_t *o)   { return rdT(a, o); }
    bool rd16(uint64_t a, uint16_t *o) { return rdT(a, o); }
    bool rd32(uint64_t a, uint32_t *o) { return rdT(a, o); }
    bool rd64(uint64_t a, uint64_t *o) { return rdT(a, o); }
    bool wr8(uint64_t a, uint8_t v)    { return wrT(a, v); }
    bool wr64(uint64_t a, uint64_t v)  { return wrT(a, v); }

    bool latch_on() { return rdna4disp_latched_on(); }
    uint32_t facts() { return garnetmetal_factory_mask_now(); }
    void facts_add(uint32_t bits) {
        __atomic_or_fetch(&gD.factBits, bits & rdna4disp::kNeedFacts, __ATOMIC_ACQ_REL);
    }

    static uint32_t cap_n() {
        const uint32_t n = __atomic_load_n(&gD.nPipes, __ATOMIC_ACQUIRE);
        return n > rdna4disp::kMaxPipes ? rdna4disp::kMaxPipes : n;
    }
    bool known_pipe(uint64_t p) { return rdna4disp::pipe_table_find(gD.pipes, cap_n(), p) >= 0; }
    bool armed() { return __atomic_load_n(&gD.armed, __ATOMIC_ACQUIRE) != 0u; }
    bool hung() { return amdgpu::n1c_hung(); }
    int32_t caller_pid() { return proc_selfpid(); }

    rdna4disp::CrashGuard &guard() { return gD.guard; }
    rdna4disp::WsRearmState &ws_rearm() { return gD.wsRearm; }
    rdna4disp::ReloadWin &rw() { return gD.reload; }
    rdna4disp::ModeChangeWin &mc() { return gD.modeChange; }
    rdna4disp::Ival &ivl() { return gD.ivl; }
    rdna4disp::MdCache &mdc() { return gD.mdc; }

    void note_autodisarm(uint32_t cause) {
        const uint32_t c = cause < rdna4disp::kAdCount ? cause : static_cast<uint32_t>(rdna4disp::kAdNone);
        __atomic_add_fetch(&gD.autoDisarms, 1ull, __ATOMIC_RELAXED);
        __atomic_store_n(&gD.autoCause, c, __ATOMIC_RELEASE);
        publish_auto_disarm_cause(c);
        DLOG("auto-disarm: %s", rdna4disp::auto_cause_name(c));
    }
    void clear_autodisarm() {
        __atomic_store_n(&gD.autoCause, 0u, __ATOMIC_RELEASE);
        publish_auto_disarm_cause(rdna4disp::kAdNone);
    }

    void note_ws_rearm(uint32_t count) {
        DLOG("ws close: bounded re-arm %u/%u (keeping +0xccf gate open for WindowServer respawn)",
             (unsigned)count, (unsigned)rdna4disp::kWsRearmBudget);
    }

    void disarm_soft() {
        __atomic_store_n(&gD.armed, 0u, __ATOMIC_RELEASE);
    }

    void clear_pipes_active() {
        const uint32_t n = cap_n();
        for (uint32_t i = 0u; i < n; ++i) {
            const uint64_t p = __atomic_load_n(&gD.pipes[i], __ATOMIC_ACQUIRE);
            if (rdna4disp::kptr_ok(p)) {
                (void)wr8(p + rdna4disp::kPipeActive, 0u);
            }
        }
    }

    void notify_accel_unavailable() {
        schedule_auto_fallback(kFbMaskAccelUnavail, syncFallbackRelease);
    }

    void note_reload(uint32_t ev) {
        if (ev == rdna4disp::kRwOpened)         DLOG("reload window opened");
        else if (ev == rdna4disp::kRwTolerated) DLOG("reload window tolerated WindowServer close");
        else if (ev == rdna4disp::kRwClosed267) DLOG("reload window settled after slot 267");
        else                                    DLOG("reload window expired");
    }

    void note_mode_change_exempt() {
        const uint64_t n = __atomic_load_n(&gD.modeChange.exempted, __ATOMIC_RELAXED);
        if (n <= 16u || (n & 0x3fu) == 0u) {
            DLOG("slot 267 exempted by display mode change (count %llu)", (unsigned long long)n);
        }
    }

    bool vbl_on() { return __atomic_load_n(&gD.vblOff, __ATOMIC_ACQUIRE) == 0u; }

    bool class_derives(uint64_t obj, const char *name) {
        uint64_t vt = 0ull;
        if (!rdna4disp::kptr_ok(obj) || !rd64(obj, &vt) || !rdna4disp::kptr_ok(vt)) return false;
        const OSMetaClass *mc = reinterpret_cast<const OSObject *>(static_cast<uintptr_t>(obj))->getMetaClass();
        for (uint32_t depth = 0u; mc && depth < 12u; ++depth, mc = mc->getSuperClass()) {
            const char *c = mc->getClassName();
            if (c && strcmp(c, name) == 0) return true;
        }
        return false;
    }

    bool vbl_sample(uint64_t pipe, rdna4disp::VblSample *s) {
        uint64_t perSec = 0ull;
        nanoseconds_to_absolutetime(1000000000ull, &perSec);
        if (perSec == 0ull || perSec > 0xffffffffull) return false;
        const uint32_t dispIdx = disp_index_for_pipe(pipe);
        if (dispIdx == 0xFFFFFFFFu) return false;
        bool ok = false;
        if (dispIdx == 0u) {
            ok = rdna4dcn::vblSample(&s->periodNs, &s->delayNs, &s->nowAbs);
        } else {
            uint32_t otg = 0u;
            uint64_t pixHz = 0ull;
            if (GarnetDisplayNub::timingForIndex(dispIdx, &otg, &pixHz)) {
                ok = rdna4dcn::vblSampleForOtg(otg, pixHz, &s->periodNs, &s->delayNs, &s->nowAbs);
            }
        }
        if (!ok) return false;
        s->numer = 1000000000u;
        s->denom = static_cast<uint32_t>(perSec);
        return true;
    }

    void note_vbl(uint32_t reason, const rdna4disp::VblPlan &p, uint64_t periodNs, uint64_t delayNs) {
        const uint32_t r = reason < rdna4disp::kVblCount ? reason : (rdna4disp::kVblCount - 1u);
        const uint64_t n = __atomic_add_fetch(&gD.vbl[r], 1ull, __ATOMIC_RELAXED);
        if (r == rdna4disp::kVblWrote) {
            gD.vblLastT         = p.t;
            gD.vblLastNext      = p.next;
            gD.vblLastPeriodAbs = p.periodAbs;
            gD.vblLastPeriodNs  = periodNs;
            gD.vblLastDelayNs   = delayNs;
        }
        if (n <= 3u || (r == rdna4disp::kVblWrote && (n & 0x1ffffu) == 0u)) {
            DLOG("vbl stamps: %s #%llu t=%llu next=%llu period=%llu ns",
                 rdna4disp::vbl_name(r), (unsigned long long)n,
                 (unsigned long long)p.t, (unsigned long long)p.next,
                 (unsigned long long)periodNs);
        }
    }

    bool transition_busy(uint64_t pipe) {
        return disp_index_for_pipe(pipe) == 0u
                   ? rdna4fbprimary::primary_pipe_should_hold_flips(
                         rdna4dcn::displayTransitionBusy(), garnet_primary_fb_wsaa_deferred())
                   : false;
    }
    uint32_t plane_format(uint64_t pipe) {
        const uint32_t dispIdx = disp_index_for_pipe(pipe);
        if (dispIdx == 0xFFFFFFFFu) return 0u;
        if (dispIdx == 0u) {
            return rdna4dcn::primaryPlaneFormat();
        }
        uint32_t otg = 0u;
        if (GarnetDisplayNub::timingForIndex(dispIdx, &otg, nullptr)) {
            return rdna4dcn::planeFormatForOtg(otg);
        }
        return 0u;
    }

    bool note_display_source(uint64_t pipe, uint64_t surf, uint64_t res, uint64_t md) {
        const uint32_t dispIdx = disp_index_for_pipe(pipe);
        if (dispIdx == 0xFFFFFFFFu) return false;
        return amdgpu::ioaccel_res::note_display_source(reinterpret_cast<void *>(res),
                                                        reinterpret_cast<void *>(surf),
                                                        dispIdx,
                                                        reinterpret_cast<void *>(md));
    }

    void note_null_pipe() {
        gD.nullPipeAdopts++;
        DLOG("adopt: NULL pipe stored by family display machine");
    }

    void note_withdraw(bool wasArmed) {
        DLOG("unlink: %s, pipes cleared", wasArmed ? "disarmed gate byte first" : "already disarmed");
    }

    void forget_pipes() {
        __atomic_store_n(&gD.armed, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gD.adopted, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gD.capsDone, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gD.nPipes, 0u, __ATOMIC_RELEASE);
        gD.pipeMap.clear();
        for (uint32_t i = 0u; i < rdna4disp::kMaxPipes; ++i) {
            __atomic_store_n(&gD.pipes[i], 0ull, __ATOMIC_RELEASE);
        }
        gD.adoptedPipe = 0ull;
    }

    void reset_primary_wsaa_defer() {
        garnet_primary_fb_reset_wsaa_defer();
    }

    // -- perform --
    bool console(uint64_t pipe, rdna4disp::ConsoleInfo *c) {
        const uint32_t dispIdx = disp_index_for_pipe(pipe);
        if (dispIdx == 0xFFFFFFFFu) return false;
        lastDispIdx = dispIdx;
        if (dispIdx != 0u) {
            return GarnetDisplayNub::activeRegionForIndex(dispIdx, &c->width, &c->height, &c->stride, &c->bytes);
        }
        uint64_t off = 0ull, len = 0ull;
        uint32_t w = 0u, h = 0u, row = 0u;
        if (!rdna4_console_region(&off, &len, &w, &h, &row)) return false;
        c->width  = w;
        c->height = h;
        c->stride = row;
        c->bytes  = len;
        return true;
    }

    uint32_t scratch_acquire(uint8_t **buf, uint32_t *cap) {
        if (!gD.scratch) return 2u;
        uint32_t exp = 0u;
        if (!__atomic_compare_exchange_n(&gD.scratchBusy, &exp, 1u, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return 1u;
        }
        *buf = gD.scratch;
        *cap = rdna4disp::kScratchBytes;
        return 0u;
    }
    void scratch_release() { __atomic_store_n(&gD.scratchBusy, 0u, __ATOMIC_RELEASE); }

    bool src_read(uint64_t md, uint64_t off, uint8_t *dst, uint64_t len) {
        if (!rdna4disp::mdc_held(gD.mdc, md)) return false;
        IOMemoryDescriptor *d = reinterpret_cast<IOMemoryDescriptor *>(static_cast<uintptr_t>(md));
        if (off > d->getLength() || len > d->getLength() - off) return false;
        return d->readBytes(static_cast<IOByteCount>(off), dst, static_cast<IOByteCount>(len)) ==
               static_cast<IOByteCount>(len);
    }

    bool console_write(uint64_t pipe, uint64_t off, const uint8_t *src, uint64_t len) {
        const uint32_t dispIdx = disp_index_for_pipe(pipe);
        if (dispIdx == 0xFFFFFFFFu) return false;
        if (dispIdx != 0u) {
            return GarnetDisplayNub::writeRegion(dispIdx, off, src, static_cast<size_t>(len));
        }
        const bool ok = rdna4_console_write(off, src, static_cast<size_t>(len));
        if (ok) {
            garnet_primary_fb_note_console_dirty();
        }
        return ok;
    }

    uint64_t now_ns() { return disp_now_ns(); }

    void note_perform(uint32_t r, uint64_t bytes, uint64_t ns) {
        const uint32_t idx = r < rdna4disp::kPfCount ? r : (rdna4disp::kPfCount - 1u);
        const uint64_t n = __atomic_add_fetch(&gD.reasons[idx], 1ull, __ATOMIC_RELAXED);
        if (r == rdna4disp::kPfCopied) {
            __atomic_add_fetch(&gD.bytes, bytes, __ATOMIC_RELAXED);
            rdna4disp::dur_note(gD.dur, ns);
        } else if (r == rdna4disp::kPfVramFlipped || r == rdna4disp::kPfVramHeldBusy) {
            rdna4disp::dur_note(gD.dur, ns);
        }
        if (amdgpu::trace_ring_enabled()) {
            uint32_t fflags = 0u;
            if (r == rdna4disp::kPfVramFlipped)  fflags |= amdgpu::trace_ring::kTraceFlagFlipZeroCopy;
            if (r == rdna4disp::kPfCopied)       fflags |= amdgpu::trace_ring::kTraceFlagFlipCopied;
            if (r == rdna4disp::kPfVramHeldBusy) fflags |= amdgpu::trace_ring::kTraceFlagFlipHeldBusy;
            if (lastDidPageon)                   fflags |= amdgpu::trace_ring::kTraceFlagFlipPageon;
            if (lastUsedDcc)                     fflags |= amdgpu::trace_ring::kTraceFlagFlipDcc;
            amdgpu::trace_ring_emit(RDNA4N_TRACE_EV_OTG_FLIP, lastDispIdx, lastOtg, 0u, n, r, ns, fflags);
        }
        if (n <= 3u || ((r == rdna4disp::kPfCopied || r == rdna4disp::kPfVramFlipped ||
                         r == rdna4disp::kPfVramHeldBusy) && (n & 0x3ffu) == 0u)) {
            DLOG("perform: %s #%llu bytes=%llu ns=%llu",
                 rdna4disp::perf_name(r), (unsigned long long)n,
                 (unsigned long long)bytes, (unsigned long long)ns);
        }
    }

    // -- Zero-copy GarnetSharedVramBo flip helpers --
    bool sync_flip_release() { return syncFallbackRelease; }

    int flip_slot(uint64_t pipe) {
        return rdna4disp::pipe_table_find(gD.pipes, cap_n(), pipe);
    }
    rdna4disp::PipeFlipTable &flips() { return gD.flips; }
    void flip_lock() {
        if (IOLock *lk = ensure_flip_lock()) IOLockLock(lk);
    }
    void flip_unlock() {
        if (IOLock *lk = __atomic_load_n(&gD.flipLock, __ATOMIC_ACQUIRE)) IOLockUnlock(lk);
    }

    bool vram_flip_active(uint64_t pipe) {
        const int slotIdx = flip_slot(pipe);
        if (slotIdx < 0) return false;
        flip_lock();
        const bool active = gD.flips.s[slotIdx].vramActive;
        flip_unlock();
        return active;
    }

    bool prepare_scanout_bo(uint64_t res, uint64_t surf, bool *outProducerBusy) {
        bool didPageon = false;
        const bool ok = amdgpu::ioaccel_res::prepare_scanout_bo_for_res(
            reinterpret_cast<void *>(static_cast<uintptr_t>(res)),
            reinterpret_cast<void *>(static_cast<uintptr_t>(surf)),
            &didPageon,
            outProducerBusy);
        if (didPageon) {
            lastDidPageon = true;
            __atomic_add_fetch(&gD.flips.pageonPerTxn, 1ull, __ATOMIC_RELAXED);
        }
        return ok;
    }

    bool pageoff_scanout_bo(uint64_t res, uint64_t surf, uint64_t md) {
        return amdgpu::ioaccel_res::pageoff_scanout_bo_for_fallback(
            reinterpret_cast<void *>(static_cast<uintptr_t>(res)),
            reinterpret_cast<void *>(static_cast<uintptr_t>(surf)),
            reinterpret_cast<void *>(static_cast<uintptr_t>(md)));
    }

    bool lookup_scanout_bo(uint64_t res, uint64_t surf, rdna4disp::ScanoutBoFlow *out) {
        if (!out) return false;
        amdgpu::ioaccel_res::ScanoutBoSnap snap {};
        if (!amdgpu::ioaccel_res::lookup_scanout_bo_for_res(
                reinterpret_cast<void *>(static_cast<uintptr_t>(res)),
                reinterpret_cast<void *>(static_cast<uintptr_t>(surf)),
                &snap)) {
            return false;
        }
        out->boToken       = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(snap.bo_token));
        out->gpuMc         = snap.gpu_mc;
        out->size          = snap.size;
        out->vramPitch     = snap.vram_pitch;
        out->width         = snap.width;
        out->height        = snap.height;
        out->vramValid     = snap.vram_valid;
        out->writeGen      = snap.write_gen;
        out->producerReady = snap.producer_ready;
        out->seedKnown     = snap.seed_known;
        out->liveSeed      = snap.live_seed;
        out->syncedSeed    = snap.synced_seed;
        out->swizzleMode   = snap.swizzle_mode;
        out->dcc           = snap.dcc;
        return true;
    }

    bool map_display_vm_bo(uint64_t boToken, uint64_t gpuMc, uint64_t sizeBytes,
                           bool enableDcc, uint64_t *outGpuVa) {
        return amdgpu::display_vm_map_vram_bo(boToken, gpuMc, sizeBytes, enableDcc, outGpuVa);
    }

    void unmap_display_vm_bo(uint64_t boToken, bool leak) {
        amdgpu::display_vm_unmap_vram_bo(boToken, leak);
    }

    void release_scanout_bo(uint64_t boToken, bool leak) {
        if (boToken != 0ull) {
            amdgpu::ioaccel_res::release_scanout_bo(
                reinterpret_cast<void *>(static_cast<uintptr_t>(boToken)), leak);
        }
    }

    bool pipe_hw_info(uint64_t pipe, rdna4disp::DispPipeHwFlow *out) {
        if (!out) return false;
        const uint32_t dispIdx = disp_index_for_pipe(pipe);
        if (dispIdx == 0xFFFFFFFFu) return false;
        rdna4dcn::DispPipeHwInfo hw {};
        if (!rdna4dcn::dispQueryPipeHw(dispIdx, &hw)) return false;
        out->ready           = hw.ready;
        out->transitionBusy  = hw.transitionBusy;
        out->hdr10Active     = hw.hdr10Active;
        out->fp16DmlReady    = hw.fp16DmlReady;
        out->tiledDmlReady   = hw.tiledDmlReady;
        out->tiledAllowed    = hw.tiledAllowed;
        out->dccDmlReady     = hw.dccDmlReady;
        out->dccAllowed      = hw.dccAllowed;
        out->vblArmed        = hw.vblArmed;
        out->dmlSlotMask     = hw.dmlSlotMask;
        out->dispIdx         = dispIdx;
        out->otg             = hw.otg;
        lastDispIdx          = dispIdx;
        lastOtg              = hw.otg;
        out->nHubps          = hw.nHubps;
        for (uint32_t i = 0u; i < 4u; ++i) out->hubps[i] = hw.hubps[i];
        out->width           = hw.width;
        out->height          = hw.height;
        out->pitchPx         = hw.pitchPx;
        out->fallbackPitchPx = hw.fallbackPitchPx;
        out->fmt             = hw.fmt;
        out->fallbackFmt     = hw.fallbackFmt;
        out->sw              = hw.sw;
        out->dcc             = hw.dcc;
        out->scanoutLo       = hw.scanoutLo;
        out->scanoutHi       = hw.scanoutHi;
        out->fallbackMc      = hw.fallbackMc;
        out->fallbackBytes   = hw.fallbackBytes;
        return true;
    }

    bool pipe_vbl_armed(uint64_t pipe) {
        const uint32_t dispIdx = disp_index_for_pipe(pipe);
        if (dispIdx == 0xFFFFFFFFu) return false;
        return (dispIdx == 0u) ? garnet_primary_fb_vbl_armed()
                               : GarnetDisplayNub::vblArmedForIndex(dispIdx);
    }

    bool ensure_pipe_surface_dml(uint64_t pipe, uint8_t targetBpp, uint32_t pitchPx,
                                 uint8_t targetSwizzle = 0u, bool targetDcc = false) {
        const uint32_t dispIdx = disp_index_for_pipe(pipe);
        if (dispIdx == 0xFFFFFFFFu) return false;
        return rdna4dcn::dispEnsurePipeBppDml(dispIdx, targetBpp, pitchPx, targetSwizzle, targetDcc);
    }

    bool program_flip(uint32_t dispIdx, uint32_t otg, const uint32_t *hubps,
                      uint32_t nHubps, uint64_t mc, bool isPrimary, uint32_t pitchPx,
                      uint32_t targetCnvcFmt, bool swapRb, bool hdr10Fp16,
                      uint32_t targetSwizzle = 0u, bool targetDcc = false,
                      uint32_t targetVmid = 0u) {
        lastDispIdx = dispIdx;
        lastOtg = otg;
        lastUsedDcc = targetDcc;
        return rdna4dcn::dispProgramFlip(dispIdx, otg, hubps, nHubps, mc, isPrimary, pitchPx,
                                         /*isRestore=*/false, targetCnvcFmt, swapRb, hdr10Fp16,
                                         targetSwizzle, targetDcc, targetVmid);
    }

    bool poll_flip_status_multi(const uint32_t *hubps, uint32_t nHubps, uint64_t expectedMc,
                                bool *outLatched, uint64_t *outEarliestMc,
                                uint64_t *outEarliestMcs = nullptr, uint32_t *outEarliestCount = nullptr) {
        return rdna4dcn::dispPollFlipStatusMulti(hubps, nHubps, expectedMc, outLatched,
                                                 outEarliestMc, outEarliestMcs, outEarliestCount);
    }

    bool sample_otg_frame_count(uint32_t otg, uint32_t *outFrameCount) {
        return rdna4dcn::dispSampleOtgFrameCount(otg, outFrameCount);
    }

    void notify_flip_waiters() {
        rdna4disp_notify_vbl(0xFFFFFFFFu);
    }

    void set_disp_flip_owned(bool owned) {
        rdna4dcn::dispSetVramFlipOwned(owned);
    }

    bool restore_pipe_fallback(uint32_t dispIdx, uint32_t otg,
                               const uint32_t *hubps, uint32_t nHubps,
                               uint64_t fallbackMc, uint32_t fallbackPitchPx,
                               uint32_t fallbackFmt) {
        return restore_pipe_fallback_hw(dispIdx, otg, hubps, nHubps, fallbackMc, fallbackPitchPx,
                                        fallbackFmt);
    }

    bool wait_fallback_latched(const uint32_t *hubps, uint32_t nHubps, uint64_t fallbackMc) {
        return wait_fallback_latched_hw(hubps, nHubps, fallbackMc);
    }

    bool wait_pending_flip_latched(uint64_t pipe, const uint32_t *hubps, uint32_t nHubps,
                                   uint32_t otg, uint64_t expectedMc) {
        if (expectedMc == 0ull || !hubps || nHubps == 0u || nHubps > rdna4disp::kMaxSlotHubps ||
            __atomic_load_n(&gD.armed, __ATOMIC_ACQUIRE) == 0u ||
            __atomic_load_n(&gD.autoFallbackStopping, __ATOMIC_ACQUIRE) != 0u ||
            hung() || transition_busy(pipe)) {
            return false;
        }
        for (uint32_t i = 0u; i < nHubps; ++i) {
            if (hubps[i] >= DCN41_NUM_PIPES) return false;
        }
        IOLock *lk = __atomic_load_n(&gD.flipLock, __ATOMIC_ACQUIRE);
        if (!lk) return false;

        const uint32_t otgSlot = (otg < DCN41_NUM_PIPES) ? otg : 0u;
        const uint64_t startNs = disp_now_ns();
        for (;;) {
            const uint32_t seqBefore = __atomic_load_n(&gD.vblSeq[otgSlot], __ATOMIC_ACQUIRE);
            bool latched = false;
            if (!rdna4dcn::dispPollFlipStatusMulti(hubps, nHubps, expectedMc, &latched, nullptr)) {
                return false;
            }
            if (latched) return true;

            if (__atomic_load_n(&gD.armed, __ATOMIC_ACQUIRE) == 0u ||
                __atomic_load_n(&gD.autoFallbackStopping, __ATOMIC_ACQUIRE) != 0u ||
                hung() || transition_busy(pipe)) {
                return false;
            }

            const uint64_t nowNs = disp_now_ns();
            const uint64_t elapsed = (nowNs >= startNs) ? (nowNs - startNs) : 0ull;
            if (elapsed >= rdna4disp::kFlipPendingWaitCapNs) {
                return false;
            }

            const uint64_t rem = rdna4disp::kFlipPendingWaitCapNs - elapsed;
            const uint64_t sliceNs = (rem < 1000000ull) ? rem : 1000000ull;
            AbsoluteTime deadline {};
            clock_interval_to_deadline(static_cast<uint32_t>(sliceNs), kNanosecondScale, &deadline);

            IOLockLock(lk);
            if (__atomic_load_n(&gD.armed, __ATOMIC_ACQUIRE) == 0u ||
                __atomic_load_n(&gD.autoFallbackStopping, __ATOMIC_ACQUIRE) != 0u ||
                hung()) {
                IOLockUnlock(lk);
                return false;
            }
            __atomic_fetch_add(&gD.flipWaiters, 1u, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&gD.vblSeq[otgSlot], __ATOMIC_SEQ_CST) == seqBefore) {
                (void)IOLockSleepDeadline(lk, &gD.flipWakeToken[otgSlot], deadline, THREAD_ABORTSAFE);
            }
            __atomic_fetch_sub(&gD.flipWaiters, 1u, __ATOMIC_ACQ_REL);
            IOLockUnlock(lk);
        }
    }

    void defer_restore_fallback(uint32_t dispIdx, uint32_t otg,
                                const uint32_t *hubps, uint32_t nHubps,
                                uint64_t fallbackMc, uint32_t fallbackPitchPx,
                                uint32_t fallbackFmt) {
        if (fallbackMc == 0ull || !hubps || nHubps == 0u) return;
        const uint32_t nh = (nHubps > rdna4disp::kMaxSlotHubps) ? rdna4disp::kMaxSlotHubps : nHubps;
        PendingFlipRestore r {};
        r.dispIdx         = dispIdx;
        r.otg             = otg;
        r.nHubps          = nh;
        for (uint32_t i = 0u; i < nh; ++i) r.hubps[i] = hubps[i];
        r.fallbackMc      = fallbackMc;
        r.fallbackPitchPx = fallbackPitchPx;
        r.fallbackFmt     = fallbackFmt;
        flip_lock();
        if (gD.deferredRestoreCount < rdna4disp::kMaxPipes) {
            gD.deferredRestore[gD.deferredRestoreCount++] = r;
        }
        flip_unlock();
        schedule_auto_fallback(kFbMaskReleaseDispFlip, false);
    }

    void defer_flip_batch(const rdna4disp::ReleaseBatch &rel, bool leakAll) {
        if (rel.count == 0u) return;
        flip_lock();
        for (uint32_t i = 0u; i < rel.count; ++i) {
            if (rel.items[i].boToken == 0ull) continue;
            if (gD.deferredRelCount < kMaxDeferredFlipRel) {
                gD.deferredRel[gD.deferredRelCount++] =
                    rdna4disp::ReleaseItem{
                        rel.items[i].boToken,
                        leakAll || rel.items[i].leak,
                        rel.items[i].vmMapped
                    };
            }
        }
        flip_unlock();
        schedule_auto_fallback(kFbMaskReleaseDispFlip, false);
    }

    void note_source(const rdna4disp::SourceLog &s) {
        if (__atomic_add_fetch(&gD.sourceLogged, 1ull, __ATOMIC_RELAXED) > 6ull) return;
        DLOG("perform source: %llux%llu stride=%llu bpe=%u fmt=%#x planes=%u res=%ux%u smLen=%llu",
             (unsigned long long)s.sw, (unsigned long long)s.sh,
             (unsigned long long)s.sbpr, (unsigned)s.bpe, (unsigned)s.fmt,
             (unsigned)s.planes, (unsigned)s.rw, (unsigned)s.rh, (unsigned long long)s.smLen);
    }

    // -- prepared-descriptor cache --
    bool md_prepare(uint64_t a, bool writable) {
        uint64_t vt = 0ull;
        if (!rdna4disp::kptr_ok(a) || !rd64(a, &vt) || !rdna4disp::kptr_ok(vt)) return false;
        IOMemoryDescriptor *d = OSDynamicCast(
            IOMemoryDescriptor, reinterpret_cast<OSObject *>(static_cast<uintptr_t>(a)));
        if (!d) return false;
        d->retain();
        if (d->prepare(writable ? kIODirectionInOut : kIODirectionOut) != kIOReturnSuccess) {
            d->release();
            return false;
        }
        return true;
    }

    void md_unprepare(uint64_t a, bool writable) {
        IOMemoryDescriptor *d = reinterpret_cast<IOMemoryDescriptor *>(static_cast<uintptr_t>(a));
        d->complete(writable ? kIODirectionInOut : kIODirectionOut);
        d->release();
    }

    void note_md(uint32_t ev, uint64_t md, uint64_t detail) {
        const uint64_t n = ev == rdna4disp::kMdNoteFill     ? gD.mdc.prepared
                         : ev == rdna4disp::kMdNoteMiss     ? gD.mdc.misses
                         : ev == rdna4disp::kMdNotePrepFail ? gD.mdc.prepFail
                         : 0ull;
        if ((ev == rdna4disp::kMdNoteFill || ev == rdna4disp::kMdNoteMiss ||
             ev == rdna4disp::kMdNotePrepFail) && n > 8u && (n & 0xffu) != 0u) {
            return;
        }
        DLOG("md cache: ev=%u md=%#llx detail=%llu prepared=%llu hits=%llu misses=%llu",
             (unsigned)ev, (unsigned long long)md, (unsigned long long)detail,
             (unsigned long long)gD.mdc.prepared, (unsigned long long)gD.mdc.hits,
             (unsigned long long)gD.mdc.misses);
    }

    // -- slot 267 --
    uint8_t *standin(uint64_t pipe) {
        const int i = rdna4disp::pipe_table_find(gD.pipes, cap_n(), pipe);
        if (i < 0) return nullptr;
        standin_init_vt();
        uint8_t *o = gStandIn[i];
        *reinterpret_cast<void ***>(o) = gStandInVt;
        return o;
    }

    void note_init_fb(uint64_t pipe, uint64_t res) {
        const uint64_t n = __atomic_add_fetch(&gD.initFb, 1ull, __ATOMIC_RELAXED);
        if (n <= 8u) {
            DLOG("slot 267 pipe=%#llx res=%#llx active=1 (call %llu)",
                 (unsigned long long)pipe, (unsigned long long)res, (unsigned long long)n);
        }
    }

    // -- adopt & arm --
    bool adopt_begin() {
        uint32_t exp = 0u;
        return __atomic_compare_exchange_n(&gD.adoptBusy, &exp, 1u, false,
                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    void adopt_end(uint32_t st) {
        gD.lastAdopt = st;
        gD.adoptTries++;
        DLOG("pipe adopt: %s (%u)", rdna4disp::status_name(st), (unsigned)st);
        __atomic_store_n(&gD.adoptBusy, 0u, __ATOMIC_RELEASE);
    }

    bool find_accel() {
        IOService *pci = garnet_driver_pci();
        if (!pci) return false;
        if (gD.accel) return gD.accel->getProvider() == pci;
        OSDictionary *m = IOService::serviceMatching("GarnetAccelerator");
        if (!m) return false;
        IOService *s = IOService::waitForMatchingService(m, 0);
        m->release();
        if (!s) return false;
        if (s->getProvider() != pci) {
            s->release();
            return false;
        }
        gD.accel = s;
        return true;
    }

    uint64_t accel_addr() {
        return gD.accel ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gD.accel)) : 0ull;
    }

    const char *class_name(uint64_t p) {
        uint64_t vt = 0ull;
        if (!rdna4disp::kptr_ok(p) || !rd64(p, &vt) || !rdna4disp::kptr_ok(vt)) return nullptr;
        const OSMetaClass *mc = reinterpret_cast<const OSObject *>(static_cast<uintptr_t>(p))->getMetaClass();
        return mc ? mc->getClassName() : nullptr;
    }

    bool class_is(uint64_t obj, const char *name) {
        const char *c = class_name(obj);
        return c && strcmp(c, name) == 0;
    }

    bool accel_layout_ok() {
        if (!find_accel()) return false;
        const uint64_t acc = accel_addr();
        const uint64_t pci = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(garnet_driver_pci()));
        uint64_t prov = 0ull;
        uint32_t f0 = 0u, f4 = 0u;
        uint8_t gate = 0xffu;
        const bool ok = class_is(acc, "GarnetAccelerator") &&
                        rd64(acc + rdna4disp::kAccelProvider, &prov) && prov == pci &&
                        rd32(acc + rdna4disp::kAccelCfgF0, &f0) &&
                        rd32(acc + rdna4disp::kAccelCfgF4, &f4) &&
                        rd8(acc + rdna4disp::kAccelPipeGate, &gate);
        if (!ok || !rdna4disp::accel_layout_ok(f0, f4, gate)) {
            DLOG("accelerator controls FAILED: ok=%d prov=%#llx pci=%#llx f0=%#x f4=%#x gate=%u",
                 (int)ok, (unsigned long long)prov, (unsigned long long)pci,
                 (unsigned)f0, (unsigned)f4, (unsigned)gate);
            return false;
        }
        return true;
    }

    IOService *find_fb() {
        IOService *fb = nullptr;
        return rdna4_display_primary(&fb) ? fb : nullptr;
    }

    rdna4disp::PipeProbe probe_pipe() {
        rdna4disp::PipeProbe p {};
        probedMap = rdna4disp::PipeFbMap {};
        if (!find_accel()) return p;
        const uint64_t acc = accel_addr();
        const uint64_t pci = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(garnet_driver_pci()));
        uint64_t prov = 0ull;
        p.accelOk = class_is(acc, "GarnetAccelerator") &&
                    rd64(acc + rdna4disp::kAccelProvider, &prov) && prov == pci;
        if (!p.accelOk) return p;

        uint64_t dm = 0ull;
        if (!rd64(acc + rdna4disp::kAccelDm, &dm) || !class_is(dm, "GarnetDisplayMachine")) {
            return p;
        }
        p.dmReadable = true;
        if (!rd32(dm + rdna4disp::kDmCount, &p.count)) p.count = 0u;
        const uint32_t slotCap = GarnetDisplayNub::slotCapacity();
        const uint32_t pubCap = 1u + GarnetDisplayNub::publishedCount();
        const uint32_t cap = (slotCap > pubCap) ? slotCap : pubCap;
        p.maxPipes = (cap > rdna4disp::kMaxPipes) ? rdna4disp::kMaxPipes : cap;
        if (p.count == 0u) return p;

        struct KnownFb {
            IOService *svc;
            uint64_t   addr;
            uint32_t   dispIdx;
            uint32_t   otg;
            bool       owned;
        } known[1u + GARNET_DISP_INDEX_MAX] {};
        uint32_t nKnown = 0u;

        if (IOService *pri = find_fb()) {
            // find_fb() already validated primary identity via rdna4_display_primary().
            known[nKnown++] = KnownFb {
                pri,
                static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pri)),
                0u,
                0u,
                true,
            };
        }
        for (uint32_t idx = 1u; idx <= GARNET_DISP_INDEX_MAX; ++idx) {
            if (IOService *sec = GarnetDisplayNub::framebufferOf(idx, /*requireOnline=*/false)) {
                uint32_t otg = 0u;
                (void)GarnetDisplayNub::timingForIndex(idx, &otg, nullptr);
                known[nKnown++] = KnownFb {
                    sec,
                    static_cast<uint64_t>(reinterpret_cast<uintptr_t>(sec)),
                    idx,
                    otg,
                    true,
                };
            }
        }

        const uint32_t inspect = (p.count > rdna4disp::kMaxPipes) ? rdna4disp::kMaxPipes : p.count;
        bool allHave = true, allClass = true, allTraced = true;
        bool allAcc = true, allDm = true, allFb = true, allOwned = true;

        for (uint32_t i = 0u; i < inspect; ++i) {
            uint64_t pipePtr = 0ull;
            if (!rd64(dm + rdna4disp::kDmPipes + static_cast<uint64_t>(i) * 8ull, &pipePtr)) {
                allHave = false;
                continue;
            }
            if (pipePtr == 0ull) {
                p.nullPipe = true;
                allHave = false;
                continue;
            }
            if (!rdna4disp::kptr_ok(pipePtr)) {
                allHave = false;
                continue;
            }
            const bool cOurs = class_is(pipePtr, "GarnetDisplayPipe");
            const bool tr = known_pipe(pipePtr);
            uint64_t a = 0ull, d = 0ull, f = 0ull;
            const bool linksOk = rd64(pipePtr + rdna4disp::kPipeAccel, &a) &&
                                 rd64(pipePtr + rdna4disp::kPipeDm, &d) &&
                                 rd64(pipePtr + rdna4disp::kPipeFb, &f);
            const bool bAcc = linksOk && a == acc;
            const bool bDm = linksOk && d == dm;

            bool bFb = false;
            bool fOwned = false;
            uint32_t dispIdx = 0u;
            uint32_t otg = 0u;
            if (linksOk && f != 0ull) {
                if (rdna4disp::pipe_map_has_fb(probedMap, f)) {
                    p.dupFb = true;
                }
                for (uint32_t k = 0u; k < nKnown; ++k) {
                    if (known[k].addr == f) {
                        bFb = true;
                        fOwned = known[k].owned;
                        dispIdx = known[k].dispIdx;
                        otg = known[k].otg;
                        break;
                    }
                }
            }

            allClass  = allClass  && cOurs;
            allTraced = allTraced && tr;
            allAcc    = allAcc    && bAcc;
            allDm     = allDm     && bDm;
            allFb     = allFb     && bFb;
            allOwned  = allOwned  && fOwned;

            if (cOurs && tr && bAcc && bDm && bFb && fOwned &&
                rdna4disp::pipe_map_insert(probedMap, pipePtr, f, dispIdx, otg)) {
                ++p.verifiedCount;
            }
        }

        for (uint32_t k = 0u; k < nKnown; ++k) {
            if (known[k].svc) known[k].svc->release();
        }

        p.havePipe  = allHave;
        p.classOurs = allHave && allClass;
        p.traced    = allHave && allTraced;
        p.backAccel = allHave && allAcc;
        p.backDm    = allHave && allDm;
        p.backFb    = allHave && allFb;
        p.fbOurs    = allHave && allOwned;
        return p;
    }

    bool request_probe() {
        const IOReturn rc = gD.accel->requestProbe(1);
        DLOG("pipe adopt: requestProbe(1) -> %#x", (unsigned)rc);
        return rc == kIOReturnSuccess;
    }

    bool adopt_retry_wait() {
        if (hung()) return false;
        IOSleep(rdna4disp::kAdoptMismatchRetrySliceMs);
        return !hung();
    }

    void note_adopt_retry(uint32_t retries, uint32_t verdict, const rdna4disp::PipeProbe &p) {
        if (verdict == rdna4disp::kOk) {
            DLOG("pipe adopt: back-links settled after %u retries (count=%u verified=%u)",
                 (unsigned)retries, (unsigned)p.count, (unsigned)p.verifiedCount);
        } else {
            DLOG("pipe adopt: mismatch after %u retries (count=%u max=%u verified=%u "
                 "bAcc=%d bDm=%d bFb=%d fbOurs=%d dupFb=%d)",
                 (unsigned)retries, (unsigned)p.count, (unsigned)p.maxPipes,
                 (unsigned)p.verifiedCount, (int)p.backAccel, (int)p.backDm,
                 (int)p.backFb, (int)p.fbOurs, (int)p.dupFb);
        }
    }

    bool publish_caps() {
        OSDictionary *d = OSDictionary::withCapacity(2);
        if (!d) return false;
        bool ok = d->setObject("DisplayPipeSupported", kOSBooleanTrue) &&
                  d->setObject("TransactionsSupported", kOSBooleanTrue);
        ok = ok && gD.accel->setProperty("IOAccelDisplayPipeCapabilities", d);
        d->release();
        if (ok) {
            OSObject *back = gD.accel->copyProperty("IOAccelDisplayPipeCapabilities");
            ok = back != nullptr;
            if (back) back->release();
        }
        if (ok) __atomic_store_n(&gD.capsDone, 1u, __ATOMIC_RELEASE);
        return ok;
    }

    void record_adopted(const rdna4disp::PipeProbe &p) {
        commit_pipe_map(probedMap);
        uint64_t dm = 0ull, pipe0 = 0ull;
        if (rd64(accel_addr() + rdna4disp::kAccelDm, &dm) &&
            rd64(dm + rdna4disp::kDmPipes, &pipe0)) {
            gD.adoptedPipe = pipe0;
        }
        if (!gD.scratch) gD.scratch = static_cast<uint8_t *>(IOMalloc(rdna4disp::kScratchBytes));
        __atomic_store_n(&gD.adopted, 1u, __ATOMIC_RELEASE);
        DLOG("pipe adopt: recorded pipes=%u (mapped=%u) pipe0=%#llx caps=1 scratch=%s",
             p.count, probedMap.count,
             (unsigned long long)gD.adoptedPipe, gD.scratch ? "ok" : "none");
    }

    bool arm_write(uint8_t v) {
        if (!gD.accel) return false;
        if (v && !gD.scratch) gD.scratch = static_cast<uint8_t *>(IOMalloc(rdna4disp::kScratchBytes));
        if (v && !gD.scratch) return false;
        const uint64_t a = accel_addr() + rdna4disp::kAccelPipeGate;
        uint8_t back = 0xffu;
        if (!wr8(a, v) || !rd8(a, &back) || back != v) return false;
        __atomic_store_n(&gD.armed, v ? 1u : 0u, __ATOMIC_RELEASE);
        gD.arms++;
        DLOG("pipe arm: accel+0xccf=%u (read back %u)", (unsigned)v, (unsigned)back);
        return true;
    }

    void disarm() {
        __atomic_store_n(&gD.armed, 0u, __ATOMIC_RELEASE);
        gD.disarms++;
        uint8_t back = 0xffu;
        if (gD.accel) {
            const uint64_t a = accel_addr() + rdna4disp::kAccelPipeGate;
            uint8_t cur = 0xffu;
            if (rd8(a, &cur) && cur <= 1u) {
                (void)wr8(a, 0u);
                (void)rd8(a, &back);
            }
        }
        DLOG("pipe disarm: accel+0xccf=%u", (unsigned)back);
    }

    void note_res62(const rdna4disp::Res62Plan &p, bool smKnown, bool surfKnown,
                    bool flagsKnown, bool bit4) {
        const uint64_t n = ++gD.res62Calls;
        if (p.handled) gD.res62Handled++;
        else           gD.res62Unhandled++;
        if (p.shortcut)        gD.res62Shortcut++;
        if (p.shortcutRefused) gD.res62Refused++;
        const uint64_t kc = p.shortcut ? gD.res62Shortcut
                          : p.shortcutRefused ? gD.res62Refused
                          : n;
        if (kc <= 8u || (kc & 0xffu) == 0u) {
            DLOG("slot 62 #%llu: handled=%d alloc=%llu bpr=%llu sm=%d surf=%d shortcut=%d/%d flags=%d bit4=%d",
                 (unsigned long long)n, (int)p.handled,
                 (unsigned long long)p.allocSize, (unsigned long long)p.bytesPerRow,
                 (int)smKnown, (int)surfKnown, (int)p.shortcut, (int)p.shortcutRefused,
                 (int)flagsKnown, (int)bit4);
        }
    }
};

uint32_t flags_word() {
    return rdna4disp::disp_flags(
        rdna4disp_latched_on(),
        __atomic_load_n(&gD.adopted, __ATOMIC_ACQUIRE) != 0u,
        __atomic_load_n(&gD.armed, __ATOMIC_ACQUIRE) != 0u,
        __atomic_load_n(&gD.capsDone, __ATOMIC_ACQUIRE) != 0u,
        rdy_shortcut(),
        rdna4_bar0_write_combined(),
        __atomic_load_n(&gD.autoCause, __ATOMIC_ACQUIRE),
        /*vramFlip=*/true);
}

} // namespace

void rdna4disp_latch_boot_args(void) {
    if (__atomic_load_n(&gLatch, __ATOMIC_ACQUIRE) == rdna4disp::kLatchUnset) {
        uint32_t v = 0u;
        const bool present = PE_parse_boot_argn("garnet-metal-disp", &v, sizeof(v));
        const UInt32 next = rdna4disp::latch_value(present, v);
        if (OSCompareAndSwap(rdna4disp::kLatchUnset, next, &gLatch)) {
            DLOG("boot-arg garnet-metal-disp %s -> display pipe %s",
                 present ? (v == 0u ? "=0" : "nonzero") : "absent (default ON)",
                 rdna4disp::latch_is_on(next) ? "ENABLED" : "OFF");
        }
    }
}

bool rdna4disp_latched_on(void) {
    UInt32 l = __atomic_load_n(&gLatch, __ATOMIC_ACQUIRE);
    if (l == rdna4disp::kLatchUnset) {
        rdna4disp_latch_boot_args();
        l = __atomic_load_n(&gLatch, __ATOMIC_ACQUIRE);
    }
    return rdna4disp::latch_is_on(l);
}

uint32_t rdna4disp_fact_bits(void) {
    return __atomic_load_n(&gD.factBits, __ATOMIC_ACQUIRE);
}

int rdna4disp_hook(void *ctx, uint32_t cls, uint32_t slot, void *self,
                   const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    (void)ctx;
    KernelEnv env;
    const int h = rdna4disp::hook_dispatch(
        env, cls, slot, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)),
        args, nargs, ret);
    if (cls == GARNET_VC_DISPLAYPIPE && slot == 276u) {
        __atomic_add_fetch(&gD.validateCalls, 1ull, __ATOMIC_RELAXED);
        if (h && ret && *ret != 0ull) {
            __atomic_add_fetch(&gD.validateRejects, 1ull, __ATOMIC_RELAXED);
        }
    }
    const int k = slot == 267u ? 0 : slot == 277u ? 1 : slot == 278u ? 2 : slot == 279u ? 3 : -1;
    if (k >= 0 && cls == GARNET_VC_DISPLAYPIPE) {
        __atomic_add_fetch(&gD.hookCalls[k], 1ull, __ATOMIC_RELAXED);
        if (h) {
            __atomic_add_fetch(&gD.hookHandled[k], 1ull, __ATOMIC_RELAXED);
            if (k == 3 && ret) {
                __atomic_add_fetch(*ret == rdna4disp::kWillPerform ? &gD.submitWill : &gD.submitPass,
                                   1ull, __ATOMIC_RELAXED);
            }
        }
    }
    return h;
}

void *rdna4disp_pci_device(void *ctx) {
    (void)ctx;
    KernelEnv env;
    return rdna4disp::pci_admit_flow(env) ? static_cast<void *>(garnet_driver_pci()) : nullptr;
}

void rdna4disp_on_trace(uint32_t event, uint64_t a, uint64_t b) {
    if (!rdna4disp_latched_on()) return;
    if (event == GARNET_TR_DM_START) {
        __atomic_add_fetch(&gD.dmStarts, 1ull, __ATOMIC_RELAXED);
        if (b) __atomic_add_fetch(&gD.dmSubst, 1ull, __ATOMIC_RELAXED);
        gD.lastDmProvider = a;
        return;
    }
    if (event != GARNET_TR_DISPPIPE) return;
    __atomic_add_fetch(&gD.pipeTraces, 1ull, __ATOMIC_RELAXED);
    if (!b || !a) return;
    __atomic_add_fetch(&gD.pipeTracesOurs, 1ull, __ATOMIC_RELAXED);
    if (rdna4disp::pipe_table_find(gD.pipes, KernelEnv::cap_n(), a) >= 0) return;
    const uint32_t i = __atomic_fetch_add(&gD.nPipes, 1u, __ATOMIC_ACQ_REL);
    if (i >= rdna4disp::kMaxPipes) {
        gD.pipeTableFull++;
        return;
    }
    __atomic_store_n(&gD.pipes[i], a, __ATOMIC_RELEASE);
}

int rdna4disp_res62(void *self, const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    if (!rdna4disp_latched_on()) return 0;
    KernelEnv env;
    // Suppress legacy SysMem shortcut (A+0x70 / kResShortcutBit) while IOAccelResource2
    // takeover is enabled or actively probing; fail-closed (kFailed / boot-arg=0 / hung)
    // clears is_cap_advertised() immediately and restores the legacy shortcut.
    const bool allowShortcut = garnet_ioaccel::res62_should_shortcut(
        rdy_shortcut(), amdgpu::ioaccel_res::is_cap_advertised());
    return rdna4disp::res62_flow(
        env, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)),
        args, nargs, ret, allowShortcut);
}

void rdna4disp_on_ws_client_closed(bool closingIsWsSession) {
    if (!rdna4disp_latched_on()) return;
    KernelEnv env;
    env.syncFallbackRelease = true;
    (void)rdna4disp::ws_client_closed_flow(env, closingIsWsSession);
}

void rdna4disp_on_hung_latched(void) {
    if (!rdna4disp_latched_on()) return;
    KernelEnv env;
    (void)rdna4disp::hung_latched_flow(env);
}

void rdna4disp_on_mode_change(void) {
    if (!rdna4disp_latched_on()) return;
    KernelEnv env;
    rdna4disp::mode_change_arm_flow(env);
}

// Software-only DisplayMachine mode-change epoch tracking (never takes fFbLock or leases).
void rdna4disp_on_dm_mode_change(bool willChange, uint64_t epoch) {
    __atomic_store_n(&gD.dmInModeChange, willChange ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gD.dmModeEpoch, epoch, __ATOMIC_RELEASE);
}

void rdna4disp_note_swap_copy(void *srcRes, void *dstRes) {
    (void)srcRes;
    (void)dstRes;
    __atomic_add_fetch(&gD.swapCopyCount, 1ull, __ATOMIC_RELAXED);
}

size_t rdna4disp_format_triage(void *pipe, char *outText, size_t outCap) {
    if (!outText || outCap == 0u) return 0u;
    const uint32_t dispIdx = pipe
        ? gD.pipeMap.lookup(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pipe)))
        : rdna4disp::kInvalidDispIndex;
    const uint32_t armed = __atomic_load_n(&gD.armed, __ATOMIC_ACQUIRE);
    const uint32_t adopted = __atomic_load_n(&gD.adopted, __ATOMIC_ACQUIRE);
    const uint32_t cause = __atomic_load_n(&gD.autoCause, __ATOMIC_ACQUIRE);
    const uint64_t dmEpoch = __atomic_load_n(&gD.dmModeEpoch, __ATOMIC_ACQUIRE);
    const uint64_t vCalls = __atomic_load_n(&gD.validateCalls, __ATOMIC_RELAXED);
    const uint64_t vRej = __atomic_load_n(&gD.validateRejects, __ATOMIC_RELAXED);
    const uint64_t swaps = __atomic_load_n(&gD.swapCopyCount, __ATOMIC_RELAXED);
    const int n = snprintf(
        outText, outCap,
        "disp=%u armed=%u adopted=%u cause=%s dmEpoch=%llu val=%llu/%llu swap=%llu",
        (unsigned)dispIdx, (unsigned)armed, (unsigned)adopted,
        rdna4disp::auto_cause_name(cause),
        (unsigned long long)dmEpoch,
        (unsigned long long)vCalls, (unsigned long long)vRej,
        (unsigned long long)swaps);
    if (n <= 0) {
        outText[0] = '\0';
        return 0u;
    }
    return (static_cast<size_t>(n) >= outCap) ? (outCap - 1u) : static_cast<size_t>(n);
}

void rdna4disp_on_primary_modeset(bool restoreHw) {
    if (rdna4disp_latched_on()) {
        KernelEnv env;
        const bool hung = env.hung();
        // Restore HUBP to 4-BPP SW_LINEAR BEFORE dispResetPipeBppDml(0u) wipes the
        // cached linear baseline snapshot so RQ/DLG/TTU and tiling latch together.
        // Callers may hold fFbLock: defer BO release to thread_call so vram_reclaim_or_defer
        // never waits on GPU sequences under fFbLock.
        rdna4disp::flip_teardown_disp_flow(
            env, /*dispIdx=*/0u, /*restoreHw=*/restoreHw && !hung,
            /*leak=*/hung || !restoreHw, /*syncRelease=*/false);
    }
    rdna4dcn::dispResetPipeBppDml(0u);
}

void rdna4disp_on_secondary_dpms_off(uint32_t displayIndex) {
    if (displayIndex == 0u) return;
    if (rdna4disp_latched_on()) {
        KernelEnv env;
        const bool hung = env.hung();
        // Restore HUBP to VMID 0 fallbackMc and retire live WindowServer IOSurface BOs BEFORE
        // HUBP_BLANK_EN freezes EARLIEST_INUSE and before dispResetPipeBppDml() clears the
        // cached SW_LINEAR baseline snapshot. Defer BO reclaim off the IOFramebuffer PM workloop.
        rdna4disp::flip_teardown_disp_flow(
            env, displayIndex, /*restoreHw=*/!hung, /*leak=*/hung, /*syncRelease=*/false);
    }
    rdna4dcn::dispResetPipeBppDml(displayIndex);
}

void rdna4disp_on_secondary_teardown(uint32_t displayIndex, bool drainedOk) {
    if (displayIndex == 0u) return;
    rdna4dcn::dispResetPipeBppDml(displayIndex);
    if (!rdna4disp_latched_on()) return;
    KernelEnv env;
    const bool leak = (!drainedOk) || env.hung();
    rdna4disp::flip_teardown_disp_flow(
        env, displayIndex, /*restoreHw=*/false, /*leak=*/leak, /*syncRelease=*/true);
}

void rdna4disp_on_unlink(void) {
    if (rdna4disp_latched_on()) {
        KernelEnv env;
        rdna4disp::withdraw_flow(env);
    }
    rdna4dcn::dispSetVramFlipOwned(false);
    IOService *a = __atomic_exchange_n(&gD.accel, static_cast<IOService *>(nullptr), __ATOMIC_ACQ_REL);
    if (a) a->release();
}

void rdna4disp_shutdown(void) {
    __atomic_store_n(&gD.autoFallbackStopping, 1u, __ATOMIC_SEQ_CST);
    rdna4disp_notify_vbl(0xFFFFFFFFu);
    rdna4disp_on_unlink();
    if (thread_call_t call = __atomic_exchange_n(&gD.autoFallbackCall, static_cast<thread_call_t>(nullptr),
                                                 __ATOMIC_ACQ_REL)) {
        (void)thread_call_cancel(call);
        for (uint32_t i = 0u; i < 1000u && __atomic_load_n(&gD.autoFallbackInFlight, __ATOMIC_ACQUIRE) != 0u; ++i) {
            IOSleep(1);
        }
        if (__atomic_load_n(&gD.autoFallbackInFlight, __ATOMIC_ACQUIRE) == 0u) {
            (void)thread_call_free(call);
        }
    }
    flush_deferred_flips();
    amdgpu::display_vm_teardown(amdgpu::n1c_hung());
    rdna4disp_notify_vbl(0xFFFFFFFFu);
    for (uint32_t i = 0u; i < 200u && __atomic_load_n(&gD.flipWaiters, __ATOMIC_ACQUIRE) != 0u; ++i) {
        rdna4disp_notify_vbl(0xFFFFFFFFu);
        IOSleep(1);
    }
    if (__atomic_load_n(&gD.flipWaiters, __ATOMIC_ACQUIRE) == 0u) {
        if (IOLock *lk = __atomic_exchange_n(&gD.flipLock, static_cast<IOLock *>(nullptr), __ATOMIC_ACQ_REL)) {
            IOLockFree(lk);
        }
    }
}

uint32_t rdna4disp_birth_arm(IOService *accel, uint64_t out[13],
                             uint32_t *failStep, uint32_t *outPipes) {
    (void)ensure_flip_lock();
    if (out) {
        for (unsigned i = 0u; i < 13u; ++i) out[i] = 0ull;
    }
    if (failStep) *failStep = 0u;
    if (outPipes) *outPipes = 0u;

    if (!rdna4disp_latched_on()) {
        if (out) out[0] = rdna4disp::kOff;
        return rdna4disp::kOff;
    }
    IOService *pci = garnet_driver_pci();
    if (!accel || !pci || accel->getProvider() != pci) {
        if (failStep) *failStep = 1u;
        if (out) out[0] = rdna4disp::kNoAccel;
        return rdna4disp::kNoAccel;
    }
    if (gD.accel != accel) {
        IOService *old = gD.accel;
        accel->retain();
        gD.accel = accel;
        if (old) old->release();
    }

    KernelEnv env;
    const uint32_t adoptSt = rdna4disp::adopt_flow(env);
    const rdna4disp::PipeProbe after = env.probe_pipe();
    if (outPipes) *outPipes = after.count;
    if (adoptSt != rdna4disp::kOk && adoptSt != rdna4disp::kAlready) {
        if (failStep) *failStep = 1u;
        if (out) out[0] = adoptSt;
        rdna4disp_on_unlink();
        return adoptSt;
    }

    const uint32_t armSt = rdna4disp::arm_flow(env, 1ull);
    if (armSt != rdna4disp::kOk) {
        if (failStep) *failStep = 2u;
        if (out) out[0] = armSt;
        rdna4disp_on_unlink();
        return armSt;
    }

    if (out) {
        out[0] = rdna4disp::kOk;
        out[1] = flags_word();
        out[2] = gD.adoptedPipe;
        out[3] = after.count;
    }
    return rdna4disp::kOk;
}

bool rdna4disp_refresh_pipes(void) {
    if (!rdna4disp_latched_on() || !rdna4disp_pipe_adopted()) return false;
    KernelEnv env;
    return rdna4disp::refresh_pipes_flow(env) == rdna4disp::kOk;
}

void rdna4disp_refresh_pipes_async(void) {
    if (!rdna4disp_latched_on() || !rdna4disp_pipe_adopted()) return;
    schedule_auto_fallback(kFbMaskRefreshPipes, /*syncFallbackAllowed=*/false);
}

bool rdna4disp_pipe_adopted(void) {
    return __atomic_load_n(&gD.adopted, __ATOMIC_ACQUIRE) != 0u;
}

bool rdna4disp_is_armed(void) {
    return __atomic_load_n(&gD.armed, __ATOMIC_ACQUIRE) != 0u;
}

bool rdna4disp_ws_rearm_pending(void) {
    return rdna4disp::ws_rearm_pending(gD.wsRearm);
}

void rdna4disp_notify_vbl(uint32_t otg) {
    if (otg < DCN41_NUM_PIPES) {
        __atomic_fetch_add(&gD.vblSeq[otg], 1u, __ATOMIC_SEQ_CST);
    } else {
        for (uint32_t p = 0u; p < DCN41_NUM_PIPES; ++p) {
            __atomic_fetch_add(&gD.vblSeq[p], 1u, __ATOMIC_SEQ_CST);
        }
    }
    if (__atomic_load_n(&gD.flipWaiters, __ATOMIC_SEQ_CST) == 0u) return;
    IOLock *lk = __atomic_load_n(&gD.flipLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);
    if (otg < DCN41_NUM_PIPES) {
        IOLockWakeup(lk, &gD.flipWakeToken[otg], /*oneThread=*/false);
    } else {
        for (uint32_t p = 0u; p < DCN41_NUM_PIPES; ++p) {
            IOLockWakeup(lk, &gD.flipWakeToken[p], /*oneThread=*/false);
        }
    }
    IOLockUnlock(lk);
}

bool rdna4disp_bo_wait_scanout_retire(const void *boToken, uint64_t timeoutNs) {
    if (!boToken ||
        __atomic_load_n(&gD.armed, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&gD.autoFallbackStopping, __ATOMIC_ACQUIRE) != 0u ||
        amdgpu::n1c_hung()) {
        return true;
    }
    IOLock *lk = __atomic_load_n(&gD.flipLock, __ATOMIC_ACQUIRE);
    if (!lk) return true;

    const uint64_t tok = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(boToken));
    const uint64_t capNs = (timeoutNs == 0ull || timeoutNs > rdna4disp::kScanoutRetireWaitCapNs)
                               ? rdna4disp::kScanoutRetireWaitCapNs
                               : timeoutNs;
    const uint64_t startNs = disp_now_ns();
    bool countedWait = false;

    for (;;) {
        IOLockLock(lk);
        const rdna4disp::ScanoutBoQuery q = rdna4disp::pipe_flip_bo_scanout_state(gD.flips, tok);
        if (q.state == rdna4disp::kScanoutBoIdle) {
            IOLockUnlock(lk);
            return true;
        }
        if (q.state == rdna4disp::kScanoutBoStationaryActive) {
            const uint64_t hz = ++gD.flips.scanoutWriteHazard;
            IOLockUnlock(lk);
            if (hz <= 4ull || (hz & 0xffull) == 0ull) {
                DLOG("scanout write hazard #%llu: disp=%u hubp=%u n=%u mc=%#llx still activeBo (no flip away)",
                     (unsigned long long)hz, (unsigned)q.dispIdx, (unsigned)q.hubp, (unsigned)q.nHubps,
                     (unsigned long long)q.boMc);
            }
            return false;
        }
        if (!countedWait) {
            ++gD.flips.scanoutWriteWaits;
            countedWait = true;
        }
        IOLockUnlock(lk);

        const uint32_t otgSlot = (q.otg < DCN41_NUM_PIPES) ? q.otg : 0u;
        const uint32_t seqBefore = __atomic_load_n(&gD.vblSeq[otgSlot], __ATOMIC_ACQUIRE);
        const uint32_t nHubps = (q.nHubps >= 1u && q.nHubps <= rdna4disp::kMaxSlotHubps) ? q.nHubps : 1u;
        bool hwLatched = false;
        uint64_t earliestMc = 0ull;
        uint64_t earliestMcs[rdna4disp::kMaxSlotHubps] {};
        uint32_t nEarliest = 0u;
        const bool pollOk = rdna4dcn::dispPollFlipStatusMulti(
            q.hubps, nHubps, q.expectedMc, &hwLatched, &earliestMc, earliestMcs, &nEarliest);
        const uint64_t nowNs = disp_now_ns();

        if (rdna4disp::scanout_bo_hw_off_surface_multi(pollOk, q.boMc, earliestMcs, nEarliest)) {
            uint32_t curFrame = 0u;
            const bool hasCurFrame = rdna4dcn::dispSampleOtgFrameCount(q.otg, &curFrame);
            rdna4disp::ReleaseBatch rel {};
            bool timedOut = false;
            uint32_t quarantined = 0u;
            IOLockLock(lk);
            if (q.slotIdx < rdna4disp::kMaxPipes) {
                rdna4disp::pipe_flip_poll_retire(gD.flips.s[q.slotIdx], pollOk, hwLatched,
                                                 earliestMc, nowNs, /*forceRelease=*/false,
                                                 /*leak=*/false, rel, &timedOut, &quarantined,
                                                 hasCurFrame, curFrame, earliestMcs, nEarliest);
                if (timedOut) ++gD.flips.txnTimeouts;
                gD.flips.boQuarantined += quarantined;
                gD.flips.boRetired += rel.count;
            }
            IOLockUnlock(lk);
            if (rel.count != 0u) {
                KernelEnv env;
                env.defer_flip_batch(rel, false);
            }
            return true;
        }

        if (!pollOk ||
            __atomic_load_n(&gD.armed, __ATOMIC_ACQUIRE) == 0u ||
            __atomic_load_n(&gD.autoFallbackStopping, __ATOMIC_ACQUIRE) != 0u ||
            amdgpu::n1c_hung()) {
            return true;
        }

        const uint64_t elapsed = (nowNs >= startNs) ? (nowNs - startNs) : 0ull;
        if (elapsed >= capNs) {
            IOLockLock(lk);
            const uint64_t to = ++gD.flips.scanoutWriteTimeouts;
            IOLockUnlock(lk);
            if (to <= 4ull || (to & 0xffull) == 0ull) {
                DLOG("scanout retire wait timeout #%llu: disp=%u hubp=%u n=%u boMc=%#llx earliest=%#llx",
                     (unsigned long long)to, (unsigned)q.dispIdx, (unsigned)q.hubp, (unsigned)nHubps,
                     (unsigned long long)q.boMc, (unsigned long long)earliestMc);
            }
            return false;
        }

        const uint64_t rem = capNs - elapsed;
        const uint64_t sliceNs = (rem < 2000000ull) ? rem : 2000000ull;
        AbsoluteTime deadline {};
        clock_interval_to_deadline(static_cast<uint32_t>(sliceNs), kNanosecondScale, &deadline);

        IOLockLock(lk);
        const rdna4disp::ScanoutBoQuery q2 = rdna4disp::pipe_flip_bo_scanout_state(gD.flips, tok);
        if (q2.state != rdna4disp::kScanoutBoRetiring ||
            __atomic_load_n(&gD.autoFallbackStopping, __ATOMIC_ACQUIRE) != 0u ||
            amdgpu::n1c_hung()) {
            IOLockUnlock(lk);
            return q2.state == rdna4disp::kScanoutBoIdle;
        }
        if (q2.otg == q.otg) {
            __atomic_fetch_add(&gD.flipWaiters, 1u, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&gD.vblSeq[otgSlot], __ATOMIC_SEQ_CST) == seqBefore) {
                (void)IOLockSleepDeadline(lk, &gD.flipWakeToken[otgSlot], deadline, THREAD_ABORTSAFE);
            }
            __atomic_fetch_sub(&gD.flipWaiters, 1u, __ATOMIC_ACQ_REL);
        }
        IOLockUnlock(lk);
    }
}

void rdna4disp_flip_counters(Rdna4DispFlipCounters *out) {
    if (!out) return;
    *out = Rdna4DispFlipCounters {};
    IOLock *lk = __atomic_load_n(&gD.flipLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockLock(lk);
    out->vramFlips            = gD.flips.vramFlips;
    out->vramSameBo           = gD.flips.vramSameBo;
    out->vramHeldBusy         = gD.flips.vramHeldBusy;
    out->txnWaits             = gD.flips.txnWaits;
    out->txnTimeouts          = gD.flips.txnTimeouts;
    out->boRetired            = gD.flips.boRetired;
    out->boQuarantined        = gD.flips.boQuarantined;
    out->scanoutWriteWaits    = gD.flips.scanoutWriteWaits;
    out->scanoutWriteTimeouts = gD.flips.scanoutWriteTimeouts;
    out->scanoutWriteHazard   = gD.flips.scanoutWriteHazard;
    if (lk) IOLockUnlock(lk);
}
