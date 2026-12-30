// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel implementation of 64-bit timeline syncobjs, bounded-DAG GPU wait vs
// software dependency queue, and Mach async waiter coalescing & drain.

#include "timeline_syncobj.hpp"

#include <string.h>
#include <IOKit/IOLib.h>

#ifdef KERNEL
#include <kern/clock.h>
#else
#include <cstdlib>
#endif

#include "amdgpu_log.h"

#define TL_LOG(fmt, ...) AMDGPU_LOG("timeline", fmt, ##__VA_ARGS__)

namespace amdgpu {
namespace timeline {

namespace {

constexpr uint64_t tl_seq_raw(uint64_t seq) {
    return garnet_timeline_seq_raw(seq);
}

inline kern_return_t pure_rc_to_kr(uint32_t rc) {
    switch (rc) {
    case GARNET_TIMELINE_OK:            return kIOReturnSuccess;
    case GARNET_TIMELINE_ERR_NO_MEMORY: return kIOReturnNoMemory;
    case GARNET_TIMELINE_ERR_NO_RES:    return kTlKrNoResources;
    case GARNET_TIMELINE_ERR_BAD_ARG:   return kIOReturnBadArgument;
    case GARNET_TIMELINE_ERR_UNSUPP:    return kIOReturnUnsupported;
    case GARNET_TIMELINE_ERR_BUSY:      return kTlKrBusy;
    case GARNET_TIMELINE_ERR_TIMEOUT:   return kIOReturnTimeout;
    case GARNET_TIMELINE_ERR_NOT_READY: return kIOReturnNotReady;
    case GARNET_TIMELINE_ERR_NOT_PERM:  return kTlKrNotPermitted;
    case GARNET_TIMELINE_ERR_ABORTED:   return kTlKrAborted;
    case GARNET_TIMELINE_ERR_NOT_FOUND: return kIOReturnNotFound;
    default:                            return kIOReturnError;
    }
}

inline void *tl_alloc_zero(size_t bytes) {
#ifdef KERNEL
    void *p = IOMalloc(bytes);
    if (p) bzero(p, bytes);
    return p;
#else
    return std::calloc(1, bytes);
#endif
}

inline void tl_free(void *p, size_t bytes) {
    if (!p) return;
#ifdef KERNEL
    IOFree(p, bytes);
#else
    (void)bytes;
    std::free(p);
#endif
}

} // namespace

uint64_t TimelineSyncobjManager::nowNs() const {
    if (clockFn_) return clockFn_(clockCtx_);
#ifdef KERNEL
    uint64_t ticks = 0ull, ns = 0ull;
    clock_get_uptime(&ticks);
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns;
#else
    return 0ull;
#endif
}

kern_return_t TimelineSyncobjManager::init(DeviceContext &dev, GMCContext &gmc,
                                           TimelineDispatchFn dispatchFn, void *dispatchCtx,
                                           TimelineFlushVmid0Fn flushFn, void *flushCtx) {
    if (dev.graphicsPowerQuarantined()) return kTlKrAborted;
    if (!lock_) {
        lock_ = IOLockAlloc();
        if (!lock_) return kIOReturnNoMemory;
    }

    if (!swQueue_) {
        swQueue_ = static_cast<DeferredSubmitSlot *>(
            tl_alloc_zero(sizeof(DeferredSubmitSlot) * GARNET_TIMELINE_SWQ_MAX_GLOBAL));
        if (!swQueue_) return kIOReturnNoMemory;
    }
    if (!roSessions_) {
        roSessions_ = static_cast<SessionRoState *>(
            tl_alloc_zero(sizeof(SessionRoState) * kMaxRoSessions));
        if (!roSessions_) {
            tl_free(swQueue_, sizeof(DeferredSubmitSlot) * GARNET_TIMELINE_SWQ_MAX_GLOBAL);
            swQueue_ = nullptr;
            return kIOReturnNoMemory;
        }
    }
#ifdef KERNEL
    if (!progressCall_) {
        progressCall_ = thread_call_allocate(&TimelineSyncobjManager::progressCallTrampoline, this);
        if (!progressCall_) {
            tl_free(roSessions_, sizeof(SessionRoState) * kMaxRoSessions);
            roSessions_ = nullptr;
            tl_free(swQueue_, sizeof(DeferredSubmitSlot) * GARNET_TIMELINE_SWQ_MAX_GLOBAL);
            swQueue_ = nullptr;
            return kIOReturnNoMemory;
        }
    }
    __atomic_store_n(&progressCallScheduled_, 0u, __ATOMIC_RELEASE);
#endif

    if (!wbCpu_) {
        kern_return_t kr = sysmem_alloc(wbMem_, GARNET_TIMELINE_WB_PAGE_BYTES, kASPageSize);
        if (kr != kIOReturnSuccess) return kr;
        memset(wbMem_.cpu, 0, GARNET_TIMELINE_WB_PAGE_BYTES);
        sysmem_wmb();

        uint64_t gpuVa = 0ull;
        kr = gmc_bind_existing(dev, gmc, wbMem_.bus, wbMem_.size, &gpuVa);
        if (kr != kIOReturnSuccess) {
            sysmem_free(wbMem_);
            wbMem_ = SysMem{};
            return kr;
        }
        if (flushFn) flushFn(flushCtx);
        wbBus_ = gpuVa;
        wbCpu_ = static_cast<uint64_t *>(wbMem_.cpu);
    }

    IOLockLock(lock_);
    dev_ = &dev;
    garnet_timeline_slab_init(&slab_, nowNs() ^ 0x47524E54544C3230ull);
    garnet_timeline_waiters_init(&waiters_);
    memset(swQueue_, 0, sizeof(DeferredSubmitSlot) * GARNET_TIMELINE_SWQ_MAX_GLOBAL);
    memset(roSessions_, 0, sizeof(SessionRoState) * kMaxRoSessions);
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL * 2u; ++i) {
        handleRoSlot_[i] = kRoSlotNone;
    }
    swQueuedCount_        = 0u;
    nextJobId_            = 1u;
    quarantined_          = false;
    s3Quiesced_           = false;
    dispatchFn_           = dispatchFn;
    dispatchCtx_          = dispatchCtx;
    flushVmid0Fn_         = flushFn;
    flushVmid0Ctx_        = flushCtx;
    totalGpuWaitsEmitted_ = 0ull;
    totalSwDeferred_      = 0ull;
    totalSwPromoted_      = 0ull;
    totalSwExpired_       = 0ull;
    totalSwCancelled_     = 0ull;
    lastResetSeqno_[0]    = 0ull;
    lastResetSeqno_[1]    = 0ull;
    memset(sigDispatchInFlight_, 0, sizeof(sigDispatchInFlight_));
    __atomic_store_n(&inited_, true, __ATOMIC_RELEASE);
    IOLockUnlock(lock_);

    TL_LOG("ready: wb_gpu=%#llx slots=%u", static_cast<unsigned long long>(wbBus_),
           GARNET_TIMELINE_MAX_GLOBAL);
    return kIOReturnSuccess;
}

void TimelineSyncobjManager::shutdown(DeviceContext &dev, GMCContext &gmc) {
    (void)dev;
    (void)gmc;
    if (!inited_ && !lock_) return;

    if (lock_) {
        IOLockLock(lock_);
        __atomic_store_n(&inited_, false, __ATOMIC_SEQ_CST);
        dev_ = nullptr;
        __atomic_fetch_add(&sigDispatchWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
        IOLockWakeup(lock_, const_cast<uint32_t *>(&sigDispatchWakeToken_), /*oneThread=*/false);
#endif
        IOLockUnlock(lock_);
    } else {
        __atomic_store_n(&inited_, false, __ATOMIC_SEQ_CST);
        dev_ = nullptr;
    }
#ifdef KERNEL
    if (progressCall_) {
        // thread_call_cancel_wait is not in com.apple.kpi.mach; drain with public KPI.
        for (uint32_t spins = 0u; __atomic_load_n(&progressCallScheduled_, __ATOMIC_ACQUIRE) != 0u; ++spins) {
            if (thread_call_cancel(progressCall_)) {
                __atomic_store_n(&progressCallScheduled_, 0u, __ATOMIC_RELEASE);
                break;
            }
            IOSleep(1);
            if (spins > 2000u) break;
        }
        (void)thread_call_cancel(progressCall_);
        thread_call_free(progressCall_);
        progressCall_ = nullptr;
    }
#endif
    __atomic_store_n(&progressPending_, 0u, __ATOMIC_RELEASE);

    // Drain every armed waiter cleanly before tearing down memory/lock.
    if (lock_) {
        DeliverItem batch[kDeliverBatchCap];
        for (;;) {
            uint32_t n = 0u;
            IOLockLock(lock_);
            inited_ = false;
            for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_WAITERS && n < kDeliverBatchCap; ++i) {
                auto &w = waiters_.slots[i];
                if (w.state == GARNET_TL_WAITER_ARMED) {
                    w.state = GARNET_TL_WAITER_TOMBSTONE;
                    if (waiters_.active_armed > 0u) waiters_.active_armed--;
                    batch[n].slotIdx = i;
                    batch[n].objId   = w.obj_id;
                    batch[n].status  = kTlKrAborted;
                    batch[n].value   = 0ull;
                    memcpy(batch[n].asyncRef, w.async_ref, sizeof(w.async_ref));
                    ++n;
                }
            }
            const bool busy = (waiters_.in_flight_deliveries > 0u);
            IOLockUnlock(lock_);

            for (uint32_t i = 0u; i < n; ++i) {
                if (asyncReleaseFn_) asyncReleaseFn_(asyncCtx_, batch[i].asyncRef);
            }
            if (n > 0u) {
                IOLockLock(lock_);
                for (uint32_t i = 0u; i < n; ++i) {
                    waiters_.slots[batch[i].slotIdx].state = GARNET_TL_WAITER_FREE;
                    waiters_.slots[batch[i].slotIdx].refcnt = 0u;
                }
                IOLockUnlock(lock_);
                continue;
            }
            if (!busy) break;
            IOSleep(1);
        }
    }

    if (wbCpu_) {
        if (!quarantined_) {
            sysmem_free(wbMem_);
        }
        wbMem_ = SysMem{};
        wbBus_ = 0ull;
        wbCpu_ = nullptr;
    }
    if (swQueue_) {
        tl_free(swQueue_, sizeof(DeferredSubmitSlot) * GARNET_TIMELINE_SWQ_MAX_GLOBAL);
        swQueue_ = nullptr;
    }
    if (roSessions_) {
        tl_free(roSessions_, sizeof(SessionRoState) * kMaxRoSessions);
        roSessions_ = nullptr;
    }
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL * 2u; ++i) {
        handleRoSlot_[i] = kRoSlotNone;
    }
    if (lock_) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
}

void TimelineSyncobjManager::setAsyncHooks(TimelineAsyncDeliverFn deliverFn,
                                           TimelineAsyncReleaseFn releaseFn,
                                           void *ctx) {
    asyncDeliverFn_ = deliverFn;
    asyncReleaseFn_ = releaseFn;
    asyncCtx_       = ctx;
}

void TimelineSyncobjManager::setClockHook(TimelineClockNsFn fn, void *ctx) {
    clockFn_  = fn;
    clockCtx_ = ctx;
}

bool TimelineSyncobjManager::isReady() const {
    return inited_ && !quarantined_ && !s3Quiesced_ && wbCpu_ != nullptr;
}

bool TimelineSyncobjManager::isQuarantined() const {
    return quarantined_;
}

uint64_t TimelineSyncobjManager::wbGpuAddrOfSlot(uint32_t objIdx) const {
    if (!wbBus_ || objIdx >= GARNET_TIMELINE_MAX_GLOBAL) return 0ull;
    return wbBus_ + static_cast<uint64_t>(objIdx) * GARNET_TIMELINE_WB_SLOT_STRIDE;
}

volatile uint64_t *TimelineSyncobjManager::wbCpuPtrOfSlot(uint32_t objIdx) const {
    if (!wbCpu_ || objIdx >= GARNET_TIMELINE_MAX_GLOBAL) return nullptr;
    return reinterpret_cast<volatile uint64_t *>(wbCpu_ + objIdx);
}

void TimelineSyncobjManager::writeWbSlotLocked(uint32_t objIdx, uint64_t value) {
    if (!wbCpu_ || objIdx >= GARNET_TIMELINE_MAX_GLOBAL) return;
    __atomic_store_n(&wbCpu_[objIdx], value, __ATOMIC_RELEASE);
    sysmem_wmb();
}

TimelineSyncobjManager::SessionRoState *TimelineSyncobjManager::findSessionRoLocked(uint64_t sessionToken) {
    if (!roSessions_ || sessionToken == 0ull) return nullptr;
    for (uint32_t i = 0u; i < kMaxRoSessions; ++i) {
        if (roSessions_[i].session_token == sessionToken && roSessions_[i].page != nullptr) {
            return &roSessions_[i];
        }
    }
    return nullptr;
}

void TimelineSyncobjManager::attachSessionRoPage(uint64_t sessionToken, rdna4n_timeline_ro_page_t *page) {
    if (!inited_ || !lock_ || !roSessions_ || sessionToken == 0ull || !page) return;
    IOLockLock(lock_);
    if (!inited_ || !roSessions_) {
        IOLockUnlock(lock_);
        return;
    }
    SessionRoState *slot = nullptr;
    for (uint32_t i = 0u; i < kMaxRoSessions; ++i) {
        if (roSessions_[i].session_token == sessionToken) {
            slot = &roSessions_[i];
            break;
        }
        if (!slot && roSessions_[i].page == nullptr) {
            slot = &roSessions_[i];
        }
    }
    if (slot) {
        slot->session_token = sessionToken;
        slot->page          = page;
        if (slot->next_gen == 0u) slot->next_gen = 1u;
    }
    IOLockUnlock(lock_);
}

void TimelineSyncobjManager::detachSessionRoPageLocked(uint64_t sessionToken) {
    if (!roSessions_ || sessionToken == 0ull) return;
    for (uint32_t i = 0u; i < kMaxRoSessions; ++i) {
        if (roSessions_[i].session_token == sessionToken) {
            if (roSessions_[i].page) {
                for (uint32_t s = 0u; s < RDNA4N_TIMELINE_RO_MAX_SLOTS; ++s) {
                    garnet_timeline_ro_slot_unbind(roSessions_[i].page, s);
                }
            }
            roSessions_[i].session_token = 0ull;
            roSessions_[i].page          = nullptr;
            roSessions_[i].next_gen      = 0u;
            break;
        }
    }
}

void TimelineSyncobjManager::detachSessionRoPage(uint64_t sessionToken) {
    if (!inited_ || !lock_ || !roSessions_ || sessionToken == 0ull) return;
    IOLockLock(lock_);
    detachSessionRoPageLocked(sessionToken);
    IOLockUnlock(lock_);
}

void TimelineSyncobjManager::bindHandleRoSlotLocked(uint32_t hi, uint64_t initialValue) {
    if (hi >= GARNET_TIMELINE_MAX_GLOBAL * 2u || !slab_.handles[hi].occupied) return;
    const uint32_t lh = slab_.handles[hi].local_handle;
    if (lh == 0u) return;
    SessionRoState *ro = findSessionRoLocked(slab_.handles[hi].session_token);
    if (!ro || !ro->page) {
        handleRoSlot_[hi] = kRoSlotNone;
        return;
    }
    // Prefer exact slot (handle - 1) for handles 1..252 (and modulo wrap beyond 252),
    // probing linearly if occupied so active handles always get a conflict-free slot.
    const uint32_t pref = (lh - 1u) % RDNA4N_TIMELINE_RO_MAX_SLOTS;
    uint32_t chosen = RDNA4N_TIMELINE_RO_MAX_SLOTS;
    for (uint32_t step = 0u; step < RDNA4N_TIMELINE_RO_MAX_SLOTS; ++step) {
        const uint32_t cand = (pref + step) % RDNA4N_TIMELINE_RO_MAX_SLOTS;
        if (__atomic_load_n(&ro->page->slots[cand].handle_gen, __ATOMIC_RELAXED) == 0ull) {
            chosen = cand;
            break;
        }
    }
    if (chosen >= RDNA4N_TIMELINE_RO_MAX_SLOTS) {
        handleRoSlot_[hi] = kRoSlotNone;
        return;
    }
    uint32_t gen = ro->next_gen++;
    if (gen == 0u) gen = ro->next_gen++;
    if (garnet_timeline_ro_slot_bind(ro->page, chosen, lh, gen, initialValue)) {
        handleRoSlot_[hi] = static_cast<uint16_t>(chosen);
    } else {
        handleRoSlot_[hi] = kRoSlotNone;
    }
}

void TimelineSyncobjManager::unbindHandleRoSlotLocked(uint32_t hi) {
    if (hi >= GARNET_TIMELINE_MAX_GLOBAL * 2u) return;
    const uint16_t slot = handleRoSlot_[hi];
    handleRoSlot_[hi] = kRoSlotNone;
    if (slot >= RDNA4N_TIMELINE_RO_MAX_SLOTS) return;
    SessionRoState *ro = findSessionRoLocked(slab_.handles[hi].session_token);
    if (ro && ro->page) {
        garnet_timeline_ro_slot_unbind(ro->page, slot);
    }
}

void TimelineSyncobjManager::publishObjValueToRoPagesLocked(uint32_t objIdx, uint64_t value) {
    if (!roSessions_ || objIdx >= GARNET_TIMELINE_MAX_GLOBAL) return;
    const uint32_t oid = slab_.objs[objIdx].obj_id;
    for (uint32_t hi = 0u; hi < GARNET_TIMELINE_MAX_GLOBAL * 2u; ++hi) {
        const auto &h = slab_.handles[hi];
        if (!h.occupied || h.obj_idx != objIdx || h.obj_id != oid) continue;
        const uint16_t slot = handleRoSlot_[hi];
        if (slot >= RDNA4N_TIMELINE_RO_MAX_SLOTS) continue;
        SessionRoState *ro = findSessionRoLocked(h.session_token);
        if (ro && ro->page) {
            garnet_timeline_ro_slot_update_monotonic(ro->page, slot, value);
        }
    }
}

void TimelineSyncobjManager::unbindObjFromRoPagesLocked(uint32_t objIdx) {
    if (!roSessions_ || objIdx >= GARNET_TIMELINE_MAX_GLOBAL) return;
    const uint32_t oid = slab_.objs[objIdx].obj_id;
    for (uint32_t hi = 0u; hi < GARNET_TIMELINE_MAX_GLOBAL * 2u; ++hi) {
        const auto &h = slab_.handles[hi];
        if (h.occupied && h.obj_idx == objIdx && h.obj_id == oid) {
            unbindHandleRoSlotLocked(hi);
        }
    }
}

bool TimelineSyncobjManager::recordDispatchedSignalLocked(uint32_t objIdx, uint32_t objId,
                                                          uint64_t sigVal, uint64_t seqno,
                                                          uint32_t ringKind, uint32_t nextDepth) {
    if (objIdx >= GARNET_TIMELINE_MAX_GLOBAL) return false;
    auto &o = slab_.objs[objIdx];
    if (!o.occupied || o.obj_id != objId) return false;
    const uint64_t rawSeqno = tl_seq_raw(seqno);
    if (sigVal > o.pending_gpu_value) {
        o.pending_gpu_value = sigVal;
        o.pending_gpu_seqno = rawSeqno;
        o.pending_ring_kind = (ringKind < 2u) ? ringKind : 0u;
        if (nextDepth > o.dag_depth) o.dag_depth = nextDepth;
        o.inflight_rings |= 1u << ringKind;
    }
    if (ringKind < 2u && rawSeqno != 0ull && rawSeqno <= lastResetSeqno_[ringKind] &&
        !o.poisoned && sigVal > o.signaled_value) {
        o.signaled_value = sigVal;
        if (o.signaled_value >= o.pending_gpu_value) {
            o.dag_depth      = 0u;
            o.inflight_rings = 0u;
        }
        writeWbSlotLocked(objIdx, o.signaled_value);
        publishObjValueToRoPagesLocked(objIdx, o.signaled_value);
        return true;
    }
    return false;
}

void TimelineSyncobjManager::invalidateHdpIfNeededLocked(bool hwAdvanced) {
    if (!hwAdvanced || !dev_ || !dev_->rmmio || s3Quiesced_ ||
        dev_->graphicsPowerQuarantined()) {
        return;
    }
    amdgpu_hdp_invalidate(*dev_);
}

void TimelineSyncobjManager::syncAllHwSlotsLocked() {
    if (!wbCpu_) return;
    sysmem_rmb();
    bool anyAdvanced = false;
    bool advancedMask[GARNET_TIMELINE_MAX_GLOBAL] {};
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL; ++i) {
        if (!slab_.objs[i].occupied) continue;
        const uint64_t hwVal = __atomic_load_n(&wbCpu_[i], __ATOMIC_ACQUIRE);
        if (garnet_timeline_sync_hw_value(&slab_.objs[i], hwVal)) {
            anyAdvanced = true;
            advancedMask[i] = true;
        }
        if (slab_.objs[i].retiring &&
            garnet_timeline_reap_retiring(&slab_, i, hwVal, quarantined_)) {
            writeWbSlotLocked(i, 0ull);
        }
    }
    // Invalidate HDP 7.0 read cache strictly BEFORE exposing newly signaled GPU values
    // in per-session read-only timeline pages.
    invalidateHdpIfNeededLocked(anyAdvanced);
    if (anyAdvanced) {
        for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL; ++i) {
            if (advancedMask[i] && slab_.objs[i].occupied) {
                publishObjValueToRoPagesLocked(i, slab_.objs[i].signaled_value);
            }
        }
    }
}

bool TimelineSyncobjManager::sessionHasDeferredJobLocked(uint64_t sessionToken) const {
    if (!swQueue_ || sessionToken == 0ull) return false;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_SWQ_MAX_GLOBAL; ++i) {
        if ((swQueue_[i].occupied || swQueue_[i].dispatching) &&
            swQueue_[i].session_token == sessionToken) return true;
    }
    return false;
}

uint32_t TimelineSyncobjManager::sessionDeferredCountLocked(uint64_t sessionToken) const {
    if (!swQueue_ || sessionToken == 0ull) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_SWQ_MAX_GLOBAL; ++i) {
        if (swQueue_[i].occupied && swQueue_[i].session_token == sessionToken) ++n;
    }
    return n;
}

uint32_t TimelineSyncobjManager::findFreeDeferredSlotLocked() const {
    if (!swQueue_) return GARNET_TIMELINE_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_SWQ_MAX_GLOBAL; ++i) {
        if (!swQueue_[i].occupied && !swQueue_[i].dispatching) return i;
    }
    return GARNET_TIMELINE_SLOT_NONE;
}

kern_return_t TimelineSyncobjManager::create(uint64_t sessionToken, uint32_t ownerUid,
                                             const rdna4n_timeline_create_in &in,
                                             rdna4n_timeline_create_out *out) {
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out));
    if (!inited_ || !lock_) { out->status = GARNET_TIMELINE_ERR_NOT_READY; return kIOReturnNotReady; }
    if (in.reserved != 0u)  { out->status = GARNET_TIMELINE_ERR_BAD_ARG;   return kIOReturnBadArgument; }

    IOLockLock(lock_);
    if (quarantined_) {
        IOLockUnlock(lock_);
        out->status = GARNET_TIMELINE_ERR_ABORTED;
        return kTlKrAborted;
    }
    syncAllHwSlotsLocked();
    uint32_t handle = 0u;
    uint32_t objIdx = GARNET_TIMELINE_SLOT_NONE;
    const uint32_t rc = garnet_timeline_create(
        &slab_, sessionToken, ownerUid, in.initial_value, in.flags, &handle, &objIdx);
    if (rc == GARNET_TIMELINE_OK && objIdx < GARNET_TIMELINE_MAX_GLOBAL) {
        writeWbSlotLocked(objIdx, in.initial_value);
        const uint32_t hi = garnet_timeline_find_handle(&slab_, sessionToken, handle);
        if (hi != GARNET_TIMELINE_SLOT_NONE) {
            bindHandleRoSlotLocked(hi, in.initial_value);
        }
        out->handle = handle;
        out->status = GARNET_TIMELINE_OK;
        out->value  = in.initial_value;
    } else {
        out->status = rc;
    }
    IOLockUnlock(lock_);
    return pure_rc_to_kr(rc);
}

kern_return_t TimelineSyncobjManager::destroy(uint64_t sessionToken, uint32_t localHandle) {
    if (!inited_ || !lock_) return kIOReturnNotReady;
    IOLockLock(lock_);
    syncAllHwSlotsLocked();
    // Release-store handle_gen = 0 strictly BEFORE freeing the handle slot so concurrent
    // userspace RO readers cleanly detect teardown and ABA reuse.
    const uint32_t preHi = garnet_timeline_find_handle(&slab_, sessionToken, localHandle);
    if (preHi != GARNET_TIMELINE_SLOT_NONE && slab_.handles[preHi].handle_refcnt <= 1u) {
        unbindHandleRoSlotLocked(preHi);
    }
    bool freed = false;
    bool ownerClosed = false;
    uint32_t objIdx = GARNET_TIMELINE_SLOT_NONE;
    const uint32_t rc = garnet_timeline_destroy_handle_ex(
        &slab_, sessionToken, localHandle, /*force_release=*/false,
        &freed, &objIdx, &ownerClosed);
    if (rc == GARNET_TIMELINE_OK && freed && objIdx < GARNET_TIMELINE_MAX_GLOBAL) {
        writeWbSlotLocked(objIdx, 0ull);
    }
    if (rc == GARNET_TIMELINE_OK && ownerClosed) {
        __atomic_fetch_add(&waitWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
        IOLockWakeup(lock_, const_cast<uint32_t *>(&waitWakeToken_), /*oneThread=*/false);
#endif
    }
    IOLockUnlock(lock_);
    if (rc == GARNET_TIMELINE_OK) {
        deliverReadyWaiters();
        pumpDeferredJobs();
    }
    return pure_rc_to_kr(rc);
}

kern_return_t TimelineSyncobjManager::query(uint64_t sessionToken, uint32_t localHandle,
                                            uint64_t *outValue, uint64_t *outFlags) {
    if (!outValue || !outFlags) return kIOReturnBadArgument;
    *outValue = 0ull;
    *outFlags = 0ull;
    if (!inited_ || !lock_) return kIOReturnNotReady;

    IOLockLock(lock_);
    const uint32_t hi = garnet_timeline_find_handle(&slab_, sessionToken, localHandle);
    if (hi == GARNET_TIMELINE_SLOT_NONE) {
        IOLockUnlock(lock_);
        return kIOReturnNotFound;
    }
    const uint32_t objIdx = slab_.handles[hi].obj_idx;
    if (wbCpu_) {
        sysmem_rmb();
        const bool advanced = garnet_timeline_sync_hw_value(
            &slab_.objs[objIdx], __atomic_load_n(&wbCpu_[objIdx], __ATOMIC_ACQUIRE));
        invalidateHdpIfNeededLocked(advanced);
        if (advanced) {
            publishObjValueToRoPagesLocked(objIdx, slab_.objs[objIdx].signaled_value);
        }
    }
    const auto &o = slab_.objs[objIdx];
    *outValue = o.signaled_value;
    uint64_t st = 0ull;
    if (o.poisoned) st |= RDNA4N_TIMELINE_STATE_POISONED;
    if (o.shared)   st |= RDNA4N_TIMELINE_STATE_SHARED;
    if (o.pending_gpu_value > o.signaled_value) st |= RDNA4N_TIMELINE_STATE_GPU_PEND;
    *outFlags = st;
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

kern_return_t TimelineSyncobjManager::signalCpu(uint64_t sessionToken, uint32_t localHandle,
                                                uint64_t value, uint64_t *outNewValue) {
    if (!inited_ || !lock_) return kIOReturnNotReady;
    IOLockLock(lock_);
    if (quarantined_) {
        IOLockUnlock(lock_);
        return kTlKrAborted;
    }
    syncAllHwSlotsLocked();
    uint32_t objIdx = GARNET_TIMELINE_SLOT_NONE;
    uint64_t newVal = 0ull;
    const uint32_t rc = garnet_timeline_signal_cpu(
        &slab_, sessionToken, localHandle, value, &objIdx, &newVal);
    if (rc == GARNET_TIMELINE_OK && objIdx < GARNET_TIMELINE_MAX_GLOBAL) {
        writeWbSlotLocked(objIdx, newVal);
        publishObjValueToRoPagesLocked(objIdx, newVal);
        __atomic_fetch_add(&waitWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
        IOLockWakeup(lock_, const_cast<uint32_t *>(&waitWakeToken_), /*oneThread=*/false);
#endif
    }
    IOLockUnlock(lock_);

    if (outNewValue) *outNewValue = newVal;
    if (rc == GARNET_TIMELINE_OK) {
        deliverReadyWaiters();
        pumpDeferredJobs();
    }
    return pure_rc_to_kr(rc);
}

kern_return_t TimelineSyncobjManager::waitSync(uint64_t sessionToken,
                                               const rdna4n_timeline_wait_in &in,
                                               rdna4n_timeline_wait_out *out) {
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out));
    if (!inited_ || !lock_) { out->status = GARNET_TIMELINE_ERR_NOT_READY; return kIOReturnNotReady; }
    if (in.flags != 0u || in.reserved != 0ull) {
        out->status = GARNET_TIMELINE_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }

    const uint64_t startNs = nowNs();
    const uint64_t capNs   = (in.timeout_ns < RDNA4N_WAIT_CAP_NS) ? in.timeout_ns : RDNA4N_WAIT_CAP_NS;

    for (;;) {
        IOLockLock(lock_);
        const uint32_t hi = garnet_timeline_find_handle(&slab_, sessionToken, in.handle);
        if (hi == GARNET_TIMELINE_SLOT_NONE) {
            IOLockUnlock(lock_);
            out->status = GARNET_TIMELINE_ERR_NOT_FOUND;
            return kIOReturnNotFound;
        }
        const uint32_t objIdx = slab_.handles[hi].obj_idx;
        if (wbCpu_) {
            sysmem_rmb();
            const bool advanced = garnet_timeline_sync_hw_value(
                &slab_.objs[objIdx], __atomic_load_n(&wbCpu_[objIdx], __ATOMIC_ACQUIRE));
            invalidateHdpIfNeededLocked(advanced);
            if (advanced) {
                publishObjValueToRoPagesLocked(objIdx, slab_.objs[objIdx].signaled_value);
            }
        }
        const auto &o = slab_.objs[objIdx];
        out->current_value = o.signaled_value;
        if (o.poisoned || quarantined_) {
            IOLockUnlock(lock_);
            out->satisfied = 0u;
            out->status    = GARNET_TIMELINE_ERR_ABORTED;
            return kTlKrAborted;
        }
        if (o.signaled_value >= in.target_value) {
            IOLockUnlock(lock_);
            out->satisfied = 1u;
            out->status    = GARNET_TIMELINE_OK;
            return kIOReturnSuccess;
        }
        if (garnet_timeline_is_unresolvable_orphan(&o, in.target_value)) {
            IOLockUnlock(lock_);
            out->satisfied = 0u;
            out->status    = GARNET_TIMELINE_ERR_ABORTED;
            return kTlKrAborted;
        }
        if (swQueuedCount_ > 0u) {
            // The awaited value may come from a queued job. Its wake-up can be missed, for example
            // when a dispatch had to be retried, so each slice also moves the queue on.
            IOLockUnlock(lock_);
            pumpDeferredJobs();
            IOLockLock(lock_);
        }
        const uint64_t now = nowNs();
        const uint64_t elapsed = (now >= startNs) ? (now - startNs) : 0ull;
        if (elapsed >= capNs) {
            IOLockUnlock(lock_);
            out->satisfied = 0u;
            out->status    = GARNET_TIMELINE_ERR_TIMEOUT;
            return kIOReturnTimeout;
        }
#ifdef KERNEL
        const uint64_t rem = capNs - elapsed;
        const uint64_t sliceNs = (rem < 1000000ull) ? rem : 1000000ull;
        AbsoluteTime deadline {};
        clock_interval_to_deadline(static_cast<uint32_t>(sliceNs), kNanosecondScale, &deadline);
        (void)IOLockSleepDeadline(lock_, const_cast<uint32_t *>(&waitWakeToken_),
                                  deadline, THREAD_ABORTSAFE);
        IOLockUnlock(lock_);
#else
        IOLockUnlock(lock_);
        IOSleep(1);
#endif
    }
}

kern_return_t TimelineSyncobjManager::registerAsyncWait(uint64_t sessionToken,
                                                        uint32_t localHandle,
                                                        uint64_t targetValue,
                                                        uint64_t flags,
                                                        uint64_t portKey,
                                                        uint64_t callbackAddr,
                                                        uint64_t refcon,
                                                        const uint64_t asyncRef[8],
                                                        bool *outAlreadySignaled) {
    if (!outAlreadySignaled || !asyncRef || flags != 0ull) return kIOReturnBadArgument;
    *outAlreadySignaled = false;
    if (!inited_ || !lock_) return kIOReturnNotReady;

    bool coalesced = false;
    IOLockLock(lock_);
    if (quarantined_) {
        IOLockUnlock(lock_);
        return kTlKrAborted;
    }
    const uint32_t hi = garnet_timeline_find_handle(&slab_, sessionToken, localHandle);
    if (hi == GARNET_TIMELINE_SLOT_NONE) {
        IOLockUnlock(lock_);
        return kIOReturnNotFound;
    }
    const uint32_t objIdx = slab_.handles[hi].obj_idx;
    if (wbCpu_) {
        sysmem_rmb();
        const bool advanced = garnet_timeline_sync_hw_value(
            &slab_.objs[objIdx], __atomic_load_n(&wbCpu_[objIdx], __ATOMIC_ACQUIRE));
        invalidateHdpIfNeededLocked(advanced);
        if (advanced) {
            publishObjValueToRoPagesLocked(objIdx, slab_.objs[objIdx].signaled_value);
        }
    }
    const auto &o = slab_.objs[objIdx];
    if (o.poisoned) {
        IOLockUnlock(lock_);
        return kTlKrAborted;
    }
    if (o.signaled_value >= targetValue) {
        *outAlreadySignaled = true;
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }
    if (garnet_timeline_is_unresolvable_orphan(&o, targetValue)) {
        IOLockUnlock(lock_);
        return kTlKrAborted;
    }

    uint32_t slot = GARNET_TIMELINE_SLOT_NONE;
    const uint32_t rc = garnet_timeline_waiter_arm(
        &waiters_, sessionToken, objIdx, o.obj_id, targetValue,
        portKey, callbackAddr, refcon, asyncRef, &coalesced, &slot);
    IOLockUnlock(lock_);

    // When coalesced into an already-armed waiter, release the duplicate Mach port ref immediately.
    if (rc == GARNET_TIMELINE_OK && coalesced && asyncReleaseFn_) {
        asyncReleaseFn_(asyncCtx_, asyncRef);
    }
    return pure_rc_to_kr(rc);
}

kern_return_t TimelineSyncobjManager::exportHandle(uint64_t sessionToken, uint32_t localHandle,
                                                   uint64_t *outToken) {
    if (!outToken) return kIOReturnBadArgument;
    *outToken = 0ull;
    if (!inited_ || !lock_) return kIOReturnNotReady;
    IOLockLock(lock_);
    const uint32_t rc = garnet_timeline_export(&slab_, sessionToken, localHandle, outToken);
    IOLockUnlock(lock_);
    return pure_rc_to_kr(rc);
}

kern_return_t TimelineSyncobjManager::importHandle(uint64_t sessionToken, uint32_t callerUid,
                                                   bool isAdmin, uint64_t exportToken,
                                                   uint32_t *outHandle, uint64_t *outValue) {
    if (!outHandle || !outValue) return kIOReturnBadArgument;
    *outHandle = 0u;
    *outValue  = 0ull;
    if (!inited_ || !lock_) return kIOReturnNotReady;
    IOLockLock(lock_);
    syncAllHwSlotsLocked();
    const uint32_t rc = garnet_timeline_import(
        &slab_, sessionToken, callerUid, isAdmin, exportToken, outHandle, outValue);
    if (rc == GARNET_TIMELINE_OK && *outHandle != 0u) {
        const uint32_t hi = garnet_timeline_find_handle(&slab_, sessionToken, *outHandle);
        if (hi != GARNET_TIMELINE_SLOT_NONE) {
            if (handleRoSlot_[hi] == kRoSlotNone) {
                bindHandleRoSlotLocked(hi, *outValue);
            } else {
                publishObjValueToRoPagesLocked(slab_.handles[hi].obj_idx, *outValue);
            }
        }
    }
    IOLockUnlock(lock_);
    return pure_rc_to_kr(rc);
}

kern_return_t TimelineSyncobjManager::resolveFenceToken(uint64_t sessionToken, uint32_t localHandle,
                                                        uint64_t *outExportToken) {
    if (!outExportToken) return kIOReturnBadArgument;
    *outExportToken = 0ull;
    if (!inited_ || !lock_) return kIOReturnNotReady;
    IOLockLock(lock_);
    const uint32_t rc = garnet_timeline_export(&slab_, sessionToken, localHandle, outExportToken);
    if (rc == GARNET_TIMELINE_OK) {
        const uint32_t hi = garnet_timeline_find_handle(&slab_, sessionToken, localHandle);
        if (hi != GARNET_TIMELINE_SLOT_NONE) {
            auto &o = slab_.objs[slab_.handles[hi].obj_idx];
            if (o.occupied && o.owner_session == sessionToken) {
                o.producer_bound = true;
            }
        }
    }
    IOLockUnlock(lock_);
    return pure_rc_to_kr(rc);
}

uint32_t TimelineSyncobjManager::inspectProducerFence(uint64_t exportToken, uint64_t targetValue,
                                                      uint64_t waitUnsubmittedNs) {
    if (!inited_ || !lock_ || exportToken == 0ull || targetValue == 0ull) {
        return GARNET_TL_PROD_DROP;
    }
    const uint64_t startNs = nowNs();
    const uint64_t capNs   = (waitUnsubmittedNs < RDNA4N_WAIT_CAP_NS)
                                 ? waitUnsubmittedNs
                                 : RDNA4N_WAIT_CAP_NS;

    for (;;) {
        IOLockLock(lock_);
        if (!inited_ || quarantined_) {
            IOLockUnlock(lock_);
            return GARNET_TL_PROD_DROP;
        }
        uint32_t found = GARNET_TIMELINE_SLOT_NONE;
        for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL; ++i) {
            if (slab_.objs[i].occupied && slab_.objs[i].shared &&
                slab_.objs[i].export_token == exportToken) {
                found = i;
                break;
            }
        }
        if (found == GARNET_TIMELINE_SLOT_NONE) {
            IOLockUnlock(lock_);
            return GARNET_TL_PROD_DROP;
        }
        if (wbCpu_) {
            sysmem_rmb();
            const bool advanced = garnet_timeline_sync_hw_value(
                &slab_.objs[found], __atomic_load_n(&wbCpu_[found], __ATOMIC_ACQUIRE));
            invalidateHdpIfNeededLocked(advanced);
            if (advanced) {
                publishObjValueToRoPagesLocked(found, slab_.objs[found].signaled_value);
            }
        }
        const uint32_t st = garnet_timeline_classify_producer_fence(&slab_.objs[found], targetValue);
        if (st != GARNET_TL_PROD_UNSUBMITTED) {
            IOLockUnlock(lock_);
            return st;
        }
        const uint64_t now = nowNs();
        const uint64_t elapsed = (now >= startNs) ? (now - startNs) : 0ull;
        if (capNs == 0ull || elapsed >= capNs) {
            IOLockUnlock(lock_);
            return GARNET_TL_PROD_DROP;
        }
#ifdef KERNEL
        const uint64_t rem = capNs - elapsed;
        const uint64_t sliceNs = (rem < 1000000ull) ? rem : 1000000ull;
        AbsoluteTime deadline {};
        clock_interval_to_deadline(static_cast<uint32_t>(sliceNs), kNanosecondScale, &deadline);
        const int sr = IOLockSleepDeadline(lock_, const_cast<uint32_t *>(&waitWakeToken_),
                                           deadline, THREAD_ABORTSAFE);
        IOLockUnlock(lock_);
        if (sr == THREAD_INTERRUPTED) {
            return GARNET_TL_PROD_DROP;
        }
#else
        IOLockUnlock(lock_);
        IOSleep(1);
#endif
    }
}

kern_return_t TimelineSyncobjManager::submitTimeline(uint64_t sessionToken,
                                                     const void *inBuf, uint32_t inBytes,
                                                     rdna4n_cs_timeline_out *out) {
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out));
    if (!inited_ || !lock_ || !swQueue_) return kIOReturnNotReady;

    GarnetTimelineSubmitView view {};
    const uint32_t prc = garnet_timeline_parse_submit(inBuf, inBytes, &view);
    if (prc != GARNET_TIMELINE_OK) return pure_rc_to_kr(prc);

    const uint8_t *raw = static_cast<const uint8_t *>(inBuf);
    rdna4n_timeline_dep waits[RDNA4N_TIMELINE_MAX_DEPS] {};
    rdna4n_timeline_dep sigs[RDNA4N_TIMELINE_MAX_DEPS] {};
    if (view.num_waits > 0u) {
        memcpy(waits, raw + view.waits_offset,
               static_cast<size_t>(view.num_waits) * sizeof(rdna4n_timeline_dep));
        for (uint32_t i = 0u; i < view.num_waits; ++i) {
            if (waits[i].flags != 0u) return kIOReturnBadArgument;
        }
    }
    if (view.num_signals > 0u) {
        memcpy(sigs, raw + view.signals_offset,
               static_cast<size_t>(view.num_signals) * sizeof(rdna4n_timeline_dep));
        for (uint32_t i = 0u; i < view.num_signals; ++i) {
            if (sigs[i].flags != 0u) return kIOReturnBadArgument;
        }
    }

    // Validate & classify all dependencies under lock_. Serialize concurrent hardware
    // RELEASE_MEM64 dispatches targeting the same timeline object so out-of-order
    // submits (e.g. 10 and 5) can never emit backward HW writebacks or lose a valid
    // lower signal if an in-flight higher dispatch fails.
    bool deferToSw = false;
    uint32_t waitObjIdx[RDNA4N_TIMELINE_MAX_DEPS] {};
    uint32_t waitObjId[RDNA4N_TIMELINE_MAX_DEPS] {};
    uint32_t waitRoute[RDNA4N_TIMELINE_MAX_DEPS] {};
    uint32_t sigObjIdx[RDNA4N_TIMELINE_MAX_DEPS] {};
    uint32_t sigObjId[RDNA4N_TIMELINE_MAX_DEPS] {};
    uint32_t maxWaitDagDepth = 0u;

    IOLockLock(lock_);
    for (;;) {
        deferToSw       = false;
        maxWaitDagDepth = 0u;
        if (!inited_ || quarantined_) {
            IOLockUnlock(lock_);
            return kTlKrAborted;
        }
        if (s3Quiesced_) {
            IOLockUnlock(lock_);
            return kIOReturnNotReady;
        }
        syncAllHwSlotsLocked();
        rdna4n_cs_ib firstIb {};
        if (view.num_ibs > 0u) {
            memcpy(&firstIb, raw + view.ibs_offset, sizeof(firstIb));
        }
        const bool sdmaBatch = (view.num_ibs > 0u && firstIb.ip_type == RDNA4N_HW_IP_SDMA);
        const uint32_t submitRing = (view.num_ibs > 0u)
            ? garnet_timeline_ring_kind_for_ip(firstIb.ip_type) : GARNET_TL_RING_NONE;

        for (uint32_t i = 0u; i < view.num_waits; ++i) {
            const uint32_t hi = garnet_timeline_find_handle(&slab_, sessionToken, waits[i].handle);
            if (hi == GARNET_TIMELINE_SLOT_NONE) {
                IOLockUnlock(lock_);
                return kIOReturnNotFound;
            }
            const uint32_t oi = slab_.handles[hi].obj_idx;
            waitObjIdx[i] = oi;
            waitObjId[i]  = slab_.objs[oi].obj_id;
            const bool hasWb = wbGpuAddrOfSlot(oi) != 0ull;
            const uint32_t route = sdmaBatch
                ? garnet_timeline_classify_sdma_wait(&slab_.objs[oi], waits[i].value, hasWb)
                : garnet_timeline_classify_wait(&slab_.objs[oi], waits[i].value, hasWb, submitRing);
            if (route == GARNET_TL_WAIT_ABORTED) {
                IOLockUnlock(lock_);
                return kTlKrAborted;
            }
            waitRoute[i] = route;
            if (route == GARNET_TL_WAIT_DEFER_SW) {
                deferToSw = true;
            } else if (route == GARNET_TL_WAIT_GPU_BOUNDED) {
                const uint32_t depth = garnet_timeline_wait_depth(&slab_.objs[oi], submitRing);
                if (depth > maxWaitDagDepth) maxWaitDagDepth = depth;
            }
        }

        for (uint32_t i = 0u; i < view.num_signals; ++i) {
            const uint32_t hi = garnet_timeline_find_handle(&slab_, sessionToken, sigs[i].handle);
            if (hi == GARNET_TIMELINE_SLOT_NONE) {
                IOLockUnlock(lock_);
                return kIOReturnNotFound;
            }
            const uint32_t oi = slab_.handles[hi].obj_idx;
            const auto &o = slab_.objs[oi];
            if (o.poisoned) {
                IOLockUnlock(lock_);
                return kTlKrAborted;
            }
            sigObjIdx[i] = oi;
            sigObjId[i]  = o.obj_id;
        }

        // Preserve per-session FIFO ordering if this session already has an older deferred job queued.
        if (sessionHasDeferredJobLocked(sessionToken)) {
            deferToSw = true;
        }

        if (deferToSw) {
            break;
        }

        bool sigBusy = false;
        for (uint32_t i = 0u; i < view.num_signals; ++i) {
            const uint32_t oi = sigObjIdx[i];
            const auto &o = slab_.objs[oi];
            if (sigs[i].value > o.signaled_value &&
                sigs[i].value > o.pending_gpu_value &&
                sigDispatchInFlight_[oi] != 0u) {
                sigBusy = true;
                break;
            }
        }
        if (!sigBusy) {
            break;
        }
#ifdef KERNEL
        AbsoluteTime deadline {};
        clock_interval_to_deadline(1000000u, kNanosecondScale, &deadline);
        const int sr = IOLockSleepDeadline(
            lock_, const_cast<uint32_t *>(&sigDispatchWakeToken_),
            deadline, THREAD_ABORTSAFE);
        if (sr == THREAD_INTERRUPTED) {
            IOLockUnlock(lock_);
            return kTlKrAborted;
        }
#else
        IOLockUnlock(lock_);
        IOSleep(1);
        IOLockLock(lock_);
#endif
    }

    if (deferToSw) {
        if (sessionDeferredCountLocked(sessionToken) >= GARNET_TIMELINE_SWQ_MAX_SESSION) {
            IOLockUnlock(lock_);
            return kTlKrNoResources;
        }
        const uint32_t slot = findFreeDeferredSlotLocked();
        if (slot == GARNET_TIMELINE_SLOT_NONE) {
            IOLockUnlock(lock_);
            return kTlKrNoResources;
        }
        DeferredSubmitSlot &d = swQueue_[slot];
        d.occupied      = true;
        d.job_id        = nextJobId_++;
        if (d.job_id == 0u) d.job_id = nextJobId_++;
        d.session_token = sessionToken;
        d.deadline_ns   = nowNs() + view.timeout_ns;
        d.ctx_id        = view.ctx_id;
        d.flags         = view.flags;
        d.fence_handle  = view.fence_handle;
        d.fence_offset  = view.fence_offset;
        d.num_ibs       = view.num_ibs;
        d.num_waits     = view.num_waits;
        d.num_signals   = view.num_signals;
        memcpy(d.ibs, raw + view.ibs_offset,
               static_cast<size_t>(view.num_ibs) * sizeof(rdna4n_cs_ib));
        for (uint32_t i = 0u; i < view.num_waits; ++i) {
            d.waits[i] = DeferredJobDep{ waitObjIdx[i], waitObjId[i], waits[i].value };
        }
        for (uint32_t i = 0u; i < view.num_signals; ++i) {
            d.signals[i] = DeferredJobDep{ sigObjIdx[i], sigObjId[i], sigs[i].value };
        }
        swQueuedCount_++;
        totalSwDeferred_++;

        out->seqno       = 0ull;
        out->flags       = RDNA4N_CS_TL_OUT_DEFERRED;
        out->deferred_id = d.job_id;
        IOLockUnlock(lock_);
        return kIOReturnSuccess;
    }

    // Ready for immediate hardware dispatch (bounded-DAG GPU waits only, NEVER raw CPU/future waits).
    if (!dispatchFn_) {
        IOLockUnlock(lock_);
        return kIOReturnNotReady;
    }

    // Copy job into heap-allocated dispatch payload (never place 2+ KiB struct on kernel stack).
    TimelineHardwareSubmit *hwJob = static_cast<TimelineHardwareSubmit *>(
        tl_alloc_zero(sizeof(TimelineHardwareSubmit)));
    if (!hwJob) {
        IOLockUnlock(lock_);
        return kIOReturnNoMemory;
    }
    hwJob->session_token = sessionToken;
    hwJob->ctx_id        = view.ctx_id;
    hwJob->flags         = view.flags;
    hwJob->fence_handle  = view.fence_handle;
    hwJob->fence_offset  = view.fence_offset;
    hwJob->num_ibs       = view.num_ibs;
    memcpy(hwJob->ibs, raw + view.ibs_offset,
           static_cast<size_t>(view.num_ibs) * sizeof(rdna4n_cs_ib));

    uint32_t nGpuWaits = 0u;
    uint32_t pinnedSlots[RDNA4N_TIMELINE_MAX_DEPS * 2u] {};
    uint32_t pinnedCount = 0u;
    for (uint32_t i = 0u; i < view.num_waits; ++i) {
        if (waitRoute[i] == GARNET_TL_WAIT_GPU_BOUNDED) {
            hwJob->gpu_waits[nGpuWaits].wb_gpu_addr = wbGpuAddrOfSlot(waitObjIdx[i]);
            hwJob->gpu_waits[nGpuWaits].value       = waits[i].value;
            ++nGpuWaits;
            slab_.objs[waitObjIdx[i]].dispatch_pins++;
            pinnedSlots[pinnedCount++] = waitObjIdx[i];
        }
    }
    hwJob->num_gpu_waits = nGpuWaits;

    uint32_t nGpuSigs = 0u;
    uint32_t sigReservedSlots[RDNA4N_TIMELINE_MAX_DEPS] {};
    uint32_t sigReservedCount = 0u;
    for (uint32_t i = 0u; i < view.num_signals; ++i) {
        const auto &o = slab_.objs[sigObjIdx[i]];
        // Monotonic max() semantics: never emit a backward or redundant RELEASE_MEM64 writeback.
        if (sigs[i].value <= o.signaled_value || sigs[i].value <= o.pending_gpu_value) {
            continue;
        }
        const uint64_t addr = wbGpuAddrOfSlot(sigObjIdx[i]);
        if (addr != 0ull) {
            bool merged = false;
            for (uint32_t j = 0u; j < nGpuSigs; ++j) {
                if (hwJob->gpu_signals[j].wb_gpu_addr == addr) {
                    if (sigs[i].value > hwJob->gpu_signals[j].value) {
                        hwJob->gpu_signals[j].value = sigs[i].value;
                    }
                    merged = true;
                    break;
                }
            }
            if (!merged) {
                hwJob->gpu_signals[nGpuSigs].wb_gpu_addr = addr;
                hwJob->gpu_signals[nGpuSigs].value       = sigs[i].value;
                ++nGpuSigs;
                slab_.objs[sigObjIdx[i]].dispatch_pins++;
                pinnedSlots[pinnedCount++] = sigObjIdx[i];
                sigDispatchInFlight_[sigObjIdx[i]]++;
                sigReservedSlots[sigReservedCount++] = sigObjIdx[i];
            }
        }
    }
    hwJob->num_gpu_sigs = nGpuSigs;
    IOLockUnlock(lock_);

    const uint32_t ringKind =
        (hwJob->num_ibs > 0u) ? garnet_timeline_ring_kind_for_ip(hwJob->ibs[0].ip_type) : 0u;
    uint64_t seqno = 0ull;
    const kern_return_t dkr = dispatchFn_(dispatchCtx_, *hwJob, &seqno);
    tl_free(hwJob, sizeof(TimelineHardwareSubmit));

    bool wokeReset = false;
    bool dispatchedSig = false;
    bool pumpAfterSig = false;
    IOLockLock(lock_);
    if (dkr == kIOReturnSuccess) {
        totalGpuWaitsEmitted_ += nGpuWaits;
        dispatchedSig = (view.num_signals > 0u);
        for (uint32_t i = 0u; i < view.num_signals; ++i) {
            if (recordDispatchedSignalLocked(sigObjIdx[i], sigObjId[i], sigs[i].value,
                                             seqno, ringKind, maxWaitDagDepth + 1u)) {
                wokeReset = true;
            }
        }
    }
    for (uint32_t r = 0u; r < sigReservedCount; ++r) {
        const uint32_t oi = sigReservedSlots[r];
        if (oi < GARNET_TIMELINE_MAX_GLOBAL && sigDispatchInFlight_[oi] > 0u) {
            sigDispatchInFlight_[oi]--;
        }
    }
    if (sigReservedCount > 0u) {
        __atomic_fetch_add(&sigDispatchWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
        IOLockWakeup(lock_, const_cast<uint32_t *>(&sigDispatchWakeToken_), /*oneThread=*/false);
#endif
        pumpAfterSig = (swQueuedCount_ > 0u);
    }
    for (uint32_t p = 0u; p < pinnedCount; ++p) {
        const uint32_t oi = pinnedSlots[p];
        if (oi < GARNET_TIMELINE_MAX_GLOBAL && slab_.objs[oi].dispatch_pins > 0u) {
            slab_.objs[oi].dispatch_pins--;
        }
    }
    syncAllHwSlotsLocked();
    if (wokeReset || dispatchedSig) {
        __atomic_fetch_add(&waitWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
        IOLockWakeup(lock_, const_cast<uint32_t *>(&waitWakeToken_), /*oneThread=*/false);
#endif
    }
    IOLockUnlock(lock_);
    if (wokeReset) {
        deliverReadyWaiters();
    }
    if (wokeReset || pumpAfterSig) {
        pumpDeferredJobs();
    }

    if (dkr != kIOReturnSuccess) return dkr;

    out->seqno = seqno;
    out->flags = (nGpuWaits > 0u ? RDNA4N_CS_TL_OUT_GPU_WAIT : 0u) |
                 (nGpuSigs  > 0u ? RDNA4N_CS_TL_OUT_GPU_SIGNAL : 0u);
    out->deferred_id = 0u;
    return kIOReturnSuccess;
}

void TimelineSyncobjManager::deliverReadyWaiters() {
    if (!inited_ || !lock_) return;

    DeliverItem batch[kDeliverBatchCap];
    for (;;) {
        uint32_t n = 0u;
        IOLockLock(lock_);
        syncAllHwSlotsLocked();

        for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_WAITERS && n < kDeliverBatchCap; ++i) {
            auto &w = waiters_.slots[i];
            if (w.state != GARNET_TL_WAITER_ARMED) continue;

            bool fire = false;
            kern_return_t st = kIOReturnSuccess;
            uint64_t curVal = 0ull;

            if (quarantined_) {
                fire = true;
                st   = kTlKrAborted;
            } else if (w.obj_idx >= GARNET_TIMELINE_MAX_GLOBAL ||
                       !slab_.objs[w.obj_idx].occupied ||
                       slab_.objs[w.obj_idx].obj_id != w.obj_id) {
                fire = true;
                st   = kTlKrAborted;
            } else {
                const auto &o = slab_.objs[w.obj_idx];
                curVal = o.signaled_value;
                if (o.poisoned) {
                    fire = true;
                    st   = kTlKrAborted;
                } else if (o.signaled_value >= w.target_value) {
                    fire = true;
                    st   = kIOReturnSuccess;
                } else if (garnet_timeline_is_unresolvable_orphan(&o, w.target_value)) {
                    fire = true;
                    st   = kTlKrAborted;
                }
            }

            if (fire) {
                w.state = GARNET_TL_WAITER_DELIVERING;
                w.refcnt++;
                if (waiters_.active_armed > 0u) waiters_.active_armed--;
                waiters_.in_flight_deliveries++;
                batch[n].slotIdx = i;
                batch[n].objId   = w.obj_id;
                batch[n].status  = st;
                batch[n].value   = curVal;
                memcpy(batch[n].asyncRef, w.async_ref, sizeof(w.async_ref));
                ++n;
            }
        }
        IOLockUnlock(lock_);

        if (n == 0u) break;

        for (uint32_t i = 0u; i < n; ++i) {
            if (asyncDeliverFn_) {
                asyncDeliverFn_(asyncCtx_, batch[i].asyncRef,
                                batch[i].status, batch[i].value, batch[i].objId);
            }
            if (asyncReleaseFn_) {
                asyncReleaseFn_(asyncCtx_, batch[i].asyncRef);
            }
        }

        IOLockLock(lock_);
        for (uint32_t i = 0u; i < n; ++i) {
            auto &w = waiters_.slots[batch[i].slotIdx];
            w.state          = GARNET_TL_WAITER_FREE;
            w.refcnt         = 0u;
            w.session_token  = 0ull;
            w.obj_idx        = GARNET_TIMELINE_SLOT_NONE;
            w.obj_id         = 0u;
            w.port_key       = 0ull;
            memset(w.async_ref, 0, sizeof(w.async_ref));
            if (waiters_.in_flight_deliveries > 0u) waiters_.in_flight_deliveries--;
            waiters_.total_delivered++;
        }
        __atomic_fetch_add(&waitWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
        IOLockWakeup(lock_, const_cast<uint32_t *>(&waitWakeToken_), /*oneThread=*/false);
#endif
        IOLockUnlock(lock_);
    }
}

void TimelineSyncobjManager::pumpDeferredJobs() {
    if (!inited_ || !lock_ || !swQueue_ || !dispatchFn_) return;

    for (uint32_t iter = 0u; iter < GARNET_TIMELINE_SWQ_MAX_GLOBAL; ++iter) {
        TimelineHardwareSubmit *hwJob = nullptr;
        DeferredJobDep promotedSigs[RDNA4N_TIMELINE_MAX_DEPS] {};
        uint32_t promotedSigCount = 0u;
        uint32_t promotedMaxDepth = 0u;
        uint32_t promotedGpuWaits = 0u;

        IOLockLock(lock_);
        if (quarantined_ || s3Quiesced_ || swQueuedCount_ == 0u) {
            IOLockUnlock(lock_);
            break;
        }
        syncAllHwSlotsLocked();
        const uint64_t now = nowNs();

        // 1. Expire timed-out or aborted deferred jobs first so dead producers never wedge slots.
        bool expiredPoisoned = false;
        for (uint32_t i = 0u; i < GARNET_TIMELINE_SWQ_MAX_GLOBAL; ++i) {
            DeferredSubmitSlot &d = swQueue_[i];
            if (!d.occupied) continue;
            bool failJob = (now >= d.deadline_ns);
            for (uint32_t w = 0u; !failJob && w < d.num_waits; ++w) {
                const uint32_t oi = d.waits[w].obj_idx;
                if (oi >= GARNET_TIMELINE_MAX_GLOBAL ||
                    !slab_.objs[oi].occupied ||
                    slab_.objs[oi].obj_id != d.waits[w].obj_id ||
                    slab_.objs[oi].poisoned ||
                    garnet_timeline_is_unresolvable_orphan(&slab_.objs[oi], d.waits[w].value)) {
                    failJob = true;
                }
            }
            if (failJob) {
                // Poison dependent signal timelines so downstream consumers abort cleanly.
                for (uint32_t s = 0u; s < d.num_signals; ++s) {
                    const uint32_t oi = d.signals[s].obj_idx;
                    if (oi < GARNET_TIMELINE_MAX_GLOBAL &&
                        slab_.objs[oi].occupied &&
                        slab_.objs[oi].obj_id == d.signals[s].obj_id) {
                        slab_.objs[oi].poisoned = true;
                        unbindObjFromRoPagesLocked(oi);
                        expiredPoisoned = true;
                    }
                }
                d.occupied = false;
                if (swQueuedCount_ > 0u) swQueuedCount_--;
                totalSwExpired_++;
            }
        }
        if (expiredPoisoned) {
            __atomic_fetch_add(&waitWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
            IOLockWakeup(lock_, const_cast<uint32_t *>(&waitWakeToken_), /*oneThread=*/false);
#endif
        }

        // 2. Select oldest FIFO job (lowest job_id) whose dependencies are all SATISFIED or GPU_BOUNDED
        //    and which is the head job for its session.
        uint32_t bestIdx = GARNET_TIMELINE_SLOT_NONE;
        uint32_t bestId  = UINT32_MAX;
        for (uint32_t i = 0u; i < GARNET_TIMELINE_SWQ_MAX_GLOBAL; ++i) {
            const DeferredSubmitSlot &d = swQueue_[i];
            if (!d.occupied) continue;

            // Enforce per-session FIFO head: no earlier job_id for the same session may exist.
            bool isHead = true;
            for (uint32_t j = 0u; j < GARNET_TIMELINE_SWQ_MAX_GLOBAL; ++j) {
                if ((swQueue_[j].occupied || swQueue_[j].dispatching) &&
                    swQueue_[j].session_token == d.session_token &&
                    swQueue_[j].job_id < d.job_id) {
                    isHead = false;
                    break;
                }
            }
            if (!isHead) continue;

            bool ready = true;
            const bool sdmaBatch = (d.num_ibs > 0u && d.ibs[0].ip_type == RDNA4N_HW_IP_SDMA);
            const uint32_t submitRing = (d.num_ibs > 0u)
                ? garnet_timeline_ring_kind_for_ip(d.ibs[0].ip_type) : GARNET_TL_RING_NONE;
            for (uint32_t w = 0u; w < d.num_waits; ++w) {
                const uint32_t oi = d.waits[w].obj_idx;
                const bool hasWb = wbGpuAddrOfSlot(oi) != 0ull;
                const uint32_t route = sdmaBatch
                    ? garnet_timeline_classify_sdma_wait(&slab_.objs[oi], d.waits[w].value, hasWb)
                    : garnet_timeline_classify_wait(&slab_.objs[oi], d.waits[w].value, hasWb, submitRing);
                if (route != GARNET_TL_WAIT_SATISFIED && route != GARNET_TL_WAIT_GPU_BOUNDED) {
                    ready = false;
                    break;
                }
            }
            for (uint32_t s = 0u; ready && s < d.num_signals; ++s) {
                const uint32_t oi = d.signals[s].obj_idx;
                if (oi < GARNET_TIMELINE_MAX_GLOBAL &&
                    slab_.objs[oi].occupied &&
                    slab_.objs[oi].obj_id == d.signals[s].obj_id &&
                    d.signals[s].value > slab_.objs[oi].signaled_value &&
                    d.signals[s].value > slab_.objs[oi].pending_gpu_value &&
                    sigDispatchInFlight_[oi] != 0u) {
                    ready = false;
                    break;
                }
            }
            if (ready && d.job_id < bestId) {
                bestId  = d.job_id;
                bestIdx = i;
            }
        }

        if (bestIdx == GARNET_TIMELINE_SLOT_NONE) {
            IOLockUnlock(lock_);
            if (expiredPoisoned) {
                deliverReadyWaiters();
            }
            break;
        }

        hwJob = static_cast<TimelineHardwareSubmit *>(
            tl_alloc_zero(sizeof(TimelineHardwareSubmit)));
        if (!hwJob) {
            IOLockUnlock(lock_);
            break;
        }

        DeferredSubmitSlot &chosen = swQueue_[bestIdx];
        hwJob->session_token = chosen.session_token;
        hwJob->ctx_id        = chosen.ctx_id;
        hwJob->flags         = chosen.flags;
        hwJob->fence_handle  = chosen.fence_handle;
        hwJob->fence_offset  = chosen.fence_offset;
        hwJob->num_ibs       = chosen.num_ibs;
        memcpy(hwJob->ibs, chosen.ibs,
               static_cast<size_t>(chosen.num_ibs) * sizeof(rdna4n_cs_ib));

        uint32_t pinnedSlots[RDNA4N_TIMELINE_MAX_DEPS * 2u] {};
        uint32_t pinnedCount = 0u;
        uint32_t sigReservedSlots[RDNA4N_TIMELINE_MAX_DEPS] {};
        uint32_t sigReservedCount = 0u;
        const bool sdmaBatch = (chosen.num_ibs > 0u && chosen.ibs[0].ip_type == RDNA4N_HW_IP_SDMA);
        const uint32_t submitRing = (chosen.num_ibs > 0u)
            ? garnet_timeline_ring_kind_for_ip(chosen.ibs[0].ip_type) : GARNET_TL_RING_NONE;
        for (uint32_t w = 0u; w < chosen.num_waits; ++w) {
            const uint32_t oi = chosen.waits[w].obj_idx;
            const bool hasWb = wbGpuAddrOfSlot(oi) != 0ull;
            const uint32_t route = sdmaBatch
                ? garnet_timeline_classify_sdma_wait(&slab_.objs[oi], chosen.waits[w].value, hasWb)
                : garnet_timeline_classify_wait(&slab_.objs[oi], chosen.waits[w].value, hasWb, submitRing);
            if (route == GARNET_TL_WAIT_GPU_BOUNDED) {
                hwJob->gpu_waits[promotedGpuWaits].wb_gpu_addr = wbGpuAddrOfSlot(oi);
                hwJob->gpu_waits[promotedGpuWaits].value       = chosen.waits[w].value;
                ++promotedGpuWaits;
                slab_.objs[oi].dispatch_pins++;
                pinnedSlots[pinnedCount++] = oi;
                const uint32_t depth = garnet_timeline_wait_depth(&slab_.objs[oi], submitRing);
                if (depth > promotedMaxDepth) promotedMaxDepth = depth;
            }
        }
        hwJob->num_gpu_waits = promotedGpuWaits;

        uint32_t nSigs = 0u;
        promotedSigCount = chosen.num_signals;
        for (uint32_t s = 0u; s < chosen.num_signals; ++s) {
            promotedSigs[s] = chosen.signals[s];
            const uint32_t oi = chosen.signals[s].obj_idx;
            if (oi < GARNET_TIMELINE_MAX_GLOBAL &&
                slab_.objs[oi].occupied &&
                slab_.objs[oi].obj_id == chosen.signals[s].obj_id) {
                const auto &o = slab_.objs[oi];
                // Monotonic max() semantics: skip stale/superseded writebacks on promotion.
                if (chosen.signals[s].value <= o.signaled_value ||
                    chosen.signals[s].value <= o.pending_gpu_value) {
                    continue;
                }
                const uint64_t addr = wbGpuAddrOfSlot(oi);
                if (addr != 0ull) {
                    bool merged = false;
                    for (uint32_t j = 0u; j < nSigs; ++j) {
                        if (hwJob->gpu_signals[j].wb_gpu_addr == addr) {
                            if (chosen.signals[s].value > hwJob->gpu_signals[j].value) {
                                hwJob->gpu_signals[j].value = chosen.signals[s].value;
                            }
                            merged = true;
                            break;
                        }
                    }
                    if (!merged) {
                        hwJob->gpu_signals[nSigs].wb_gpu_addr = addr;
                        hwJob->gpu_signals[nSigs].value       = chosen.signals[s].value;
                        ++nSigs;
                        slab_.objs[oi].dispatch_pins++;
                        pinnedSlots[pinnedCount++] = oi;
                        sigDispatchInFlight_[oi]++;
                        sigReservedSlots[sigReservedCount++] = oi;
                    }
                }
            }
        }
        hwJob->num_gpu_sigs = nSigs;

        chosen.occupied = false;
        chosen.dispatching = true; // keeps the slot and the session's order while unlocked
        if (swQueuedCount_ > 0u) swQueuedCount_--;
        IOLockUnlock(lock_);

        const uint32_t ringKind =
            (hwJob->num_ibs > 0u) ? garnet_timeline_ring_kind_for_ip(hwJob->ibs[0].ip_type) : 0u;
        uint64_t seqno = 0ull;
        const kern_return_t dkr = dispatchFn_(dispatchCtx_, *hwJob, &seqno);
        tl_free(hwJob, sizeof(TimelineHardwareSubmit));

        bool wokeReset = false;
        IOLockLock(lock_);
        chosen.dispatching = false;
        const bool retryableDispatch = (dkr == kIOReturnNoResources ||
                                        dkr == kIOReturnNoMemory ||
                                        dkr == kIOReturnNoSpace);
        if (dkr == kIOReturnSuccess) {
            totalSwPromoted_++;
            totalGpuWaitsEmitted_ += promotedGpuWaits;
            for (uint32_t s = 0u; s < promotedSigCount; ++s) {
                if (recordDispatchedSignalLocked(promotedSigs[s].obj_idx, promotedSigs[s].obj_id,
                                                 promotedSigs[s].value, seqno, ringKind,
                                                 promotedMaxDepth + 1u)) {
                    wokeReset = true;
                }
            }
        } else {
            if (retryableDispatch) {
                chosen.occupied = true;
                swQueuedCount_++;
            } else {
                for (uint32_t s = 0u; s < promotedSigCount; ++s) {
                    const uint32_t oi = promotedSigs[s].obj_idx;
                    if (oi < GARNET_TIMELINE_MAX_GLOBAL &&
                        slab_.objs[oi].occupied &&
                        slab_.objs[oi].obj_id == promotedSigs[s].obj_id) {
                        slab_.objs[oi].poisoned = true;
                        unbindObjFromRoPagesLocked(oi);
                    }
                }
            }
        }
        for (uint32_t r = 0u; r < sigReservedCount; ++r) {
            const uint32_t oi = sigReservedSlots[r];
            if (oi < GARNET_TIMELINE_MAX_GLOBAL && sigDispatchInFlight_[oi] > 0u) {
                sigDispatchInFlight_[oi]--;
            }
        }
        if (sigReservedCount > 0u) {
            __atomic_fetch_add(&sigDispatchWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
            IOLockWakeup(lock_, const_cast<uint32_t *>(&sigDispatchWakeToken_), /*oneThread=*/false);
#endif
        }
        for (uint32_t p = 0u; p < pinnedCount; ++p) {
            const uint32_t oi = pinnedSlots[p];
            if (oi < GARNET_TIMELINE_MAX_GLOBAL && slab_.objs[oi].dispatch_pins > 0u) {
                slab_.objs[oi].dispatch_pins--;
            }
        }
        syncAllHwSlotsLocked();
        const bool dispatchPoisoned = (dkr != kIOReturnSuccess && promotedSigCount > 0u &&
                                       !retryableDispatch);
        if (wokeReset || promotedSigCount > 0u) {
            __atomic_fetch_add(&waitWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
            IOLockWakeup(lock_, const_cast<uint32_t *>(&waitWakeToken_), /*oneThread=*/false);
#endif
        }
        IOLockUnlock(lock_);
        if (wokeReset || expiredPoisoned || dispatchPoisoned) {
            deliverReadyWaiters();
        }
        if (retryableDispatch) break;
    }
}

#ifdef KERNEL
void TimelineSyncobjManager::progressCallTrampoline(thread_call_param_t p0, thread_call_param_t) {
    TimelineSyncobjManager *self = static_cast<TimelineSyncobjManager *>(p0);
    if (!self) return;
    if (__atomic_load_n(&self->inited_, __ATOMIC_ACQUIRE)) {
        self->onProgress();
    }
    __atomic_store_n(&self->progressCallScheduled_, 0u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&self->inited_, __ATOMIC_SEQ_CST) &&
        __atomic_load_n(&self->progressPending_, __ATOMIC_ACQUIRE) != 0u &&
        self->progressCall_ &&
        __atomic_exchange_n(&self->progressCallScheduled_, 1u, __ATOMIC_SEQ_CST) == 0u) {
        if (!__atomic_load_n(&self->inited_, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&self->progressCallScheduled_, 0u, __ATOMIC_RELEASE);
        } else {
            (void)thread_call_enter(self->progressCall_);
        }
    }
}
#endif

void TimelineSyncobjManager::notifyProgressAsync() {
    if (!__atomic_load_n(&inited_, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&progressPending_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
    if (progressCall_ &&
        __atomic_exchange_n(&progressCallScheduled_, 1u, __ATOMIC_SEQ_CST) == 0u) {
        if (!__atomic_load_n(&inited_, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&progressCallScheduled_, 0u, __ATOMIC_RELEASE);
            return;
        }
        (void)thread_call_enter(progressCall_);
    }
#endif
}

void TimelineSyncobjManager::onProgress() {
    if (!__atomic_load_n(&inited_, __ATOMIC_ACQUIRE) || !lock_) return;
    do {
        __atomic_store_n(&progressPending_, 0u, __ATOMIC_RELEASE);
        IOLockLock(lock_);
        syncAllHwSlotsLocked();
        __atomic_fetch_add(&waitWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
        IOLockWakeup(lock_, const_cast<uint32_t *>(&waitWakeToken_), /*oneThread=*/false);
#endif
        IOLockUnlock(lock_);

        deliverReadyWaiters();
        pumpDeferredJobs();
    } while (__atomic_load_n(&inited_, __ATOMIC_ACQUIRE) &&
             __atomic_load_n(&progressPending_, __ATOMIC_ACQUIRE) != 0u);
}

void TimelineSyncobjManager::drainSession(uint64_t sessionToken) {
    if (!inited_ || !lock_ || sessionToken == 0ull) return;

    // 1. Cancel every SW-queued deferred submit owned by this session so it never touches hardware,
    //    and poison its target signal timelines so cross-session waiters abort instead of hanging.
    bool wokeConsumers = false;
    IOLockLock(lock_);
    if (swQueue_) {
        bool poisonedAny = false;
        for (uint32_t i = 0u; i < GARNET_TIMELINE_SWQ_MAX_GLOBAL; ++i) {
            DeferredSubmitSlot &d = swQueue_[i];
            if (d.occupied && d.session_token == sessionToken) {
                for (uint32_t s = 0u; s < d.num_signals; ++s) {
                    const uint32_t oi = d.signals[s].obj_idx;
                    if (oi < GARNET_TIMELINE_MAX_GLOBAL &&
                        slab_.objs[oi].occupied &&
                        slab_.objs[oi].obj_id == d.signals[s].obj_id) {
                        slab_.objs[oi].poisoned = true;
                        unbindObjFromRoPagesLocked(oi);
                        poisonedAny = true;
                    }
                }
                d.occupied = false;
                if (swQueuedCount_ > 0u) swQueuedCount_--;
                totalSwCancelled_++;
            }
        }
        if (poisonedAny) {
            wokeConsumers = true;
            __atomic_fetch_add(&waitWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
            IOLockWakeup(lock_, const_cast<uint32_t *>(&waitWakeToken_), /*oneThread=*/false);
#endif
        }
    }
    IOLockUnlock(lock_);

    // 2. Tombstone and release every Armed async waiter for this session, and wait until all
    //    in-flight Delivering callbacks for this session complete (prevents clientClose() UAF).
    DeliverItem batch[kDeliverBatchCap];
    for (;;) {
        uint32_t n = 0u;
        bool hasDelivering = false;
        IOLockLock(lock_);
        for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_WAITERS; ++i) {
            auto &w = waiters_.slots[i];
            if (w.session_token != sessionToken) continue;
            if (w.state == GARNET_TL_WAITER_ARMED && n < kDeliverBatchCap) {
                w.state = GARNET_TL_WAITER_TOMBSTONE;
                if (waiters_.active_armed > 0u) waiters_.active_armed--;
                batch[n].slotIdx = i;
                batch[n].objId   = w.obj_id;
                batch[n].status  = kTlKrAborted;
                batch[n].value   = 0ull;
                memcpy(batch[n].asyncRef, w.async_ref, sizeof(w.async_ref));
                ++n;
            } else if (w.state == GARNET_TL_WAITER_DELIVERING) {
                hasDelivering = true;
            }
        }
        IOLockUnlock(lock_);

        for (uint32_t i = 0u; i < n; ++i) {
            if (asyncReleaseFn_) asyncReleaseFn_(asyncCtx_, batch[i].asyncRef);
        }
        if (n > 0u) {
            IOLockLock(lock_);
            for (uint32_t i = 0u; i < n; ++i) {
                auto &w = waiters_.slots[batch[i].slotIdx];
                w.state         = GARNET_TL_WAITER_FREE;
                w.refcnt        = 0u;
                w.session_token = 0ull;
                w.port_key      = 0ull;
                memset(w.async_ref, 0, sizeof(w.async_ref));
                waiters_.total_drained_on_close++;
            }
            IOLockUnlock(lock_);
            continue;
        }
        if (!hasDelivering) break;
        IOSleep(1);
    }

    // 3. Release all timeline syncobj handles held by this session (slots with in-flight
    //    GPU RELEASE_MEM enter retiring state and are NOT recycled until GPU write completes),
    //    and unbind/detach this session's read-only timeline counter page.
    IOLockLock(lock_);
    syncAllHwSlotsLocked();
    bool ownerClosedAny = false;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL * 2u; ++i) {
        if (slab_.handles[i].occupied && slab_.handles[i].session_token == sessionToken) {
            const uint32_t lh = slab_.handles[i].local_handle;
            unbindHandleRoSlotLocked(i);
            bool freed = false;
            bool ownerClosed = false;
            uint32_t oi = GARNET_TIMELINE_SLOT_NONE;
            (void)garnet_timeline_destroy_handle_ex(
                &slab_, sessionToken, lh, /*force_release=*/true, &freed, &oi, &ownerClosed);
            if (freed && oi < GARNET_TIMELINE_MAX_GLOBAL) {
                writeWbSlotLocked(oi, 0ull);
            }
            if (ownerClosed) {
                ownerClosedAny = true;
            }
        }
    }
    detachSessionRoPageLocked(sessionToken);
    if (ownerClosedAny) {
        wokeConsumers = true;
        __atomic_fetch_add(&waitWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
        IOLockWakeup(lock_, const_cast<uint32_t *>(&waitWakeToken_), /*oneThread=*/false);
#endif
    }
    IOLockUnlock(lock_);
    if (wokeConsumers) {
        deliverReadyWaiters();
        pumpDeferredJobs();
    }
}

void TimelineSyncobjManager::completeOnRingReset(uint32_t ringKind, uint64_t resetSeqno) {
    if (!inited_ || !lock_ || ringKind >= 2u) return;
    resetSeqno = tl_seq_raw(resetSeqno);
    bool anyAdvanced = false;
    IOLockLock(lock_);
    syncAllHwSlotsLocked();
    if (resetSeqno > lastResetSeqno_[ringKind]) {
        lastResetSeqno_[ringKind] = resetSeqno;
    }
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL; ++i) {
        auto &o = slab_.objs[i];
        if (!o.occupied || o.poisoned) continue;
        if (o.pending_ring_kind != ringKind) continue;
        if (o.pending_gpu_value <= o.signaled_value) continue;
        if (o.pending_gpu_seqno != 0ull && o.pending_gpu_seqno > resetSeqno) continue;
        o.signaled_value = o.pending_gpu_value;
        o.dag_depth = 0u;
        o.inflight_rings = 0u;
        writeWbSlotLocked(i, o.signaled_value);
        publishObjValueToRoPagesLocked(i, o.signaled_value);
        anyAdvanced = true;
        if (o.retiring && garnet_timeline_reap_retiring(&slab_, i, o.signaled_value, quarantined_)) {
            writeWbSlotLocked(i, 0ull);
        }
    }
    if (anyAdvanced) {
        __atomic_fetch_add(&waitWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
        IOLockWakeup(lock_, const_cast<uint32_t *>(&waitWakeToken_), /*oneThread=*/false);
#endif
    }
    IOLockUnlock(lock_);
    if (anyAdvanced) {
        deliverReadyWaiters();
        pumpDeferredJobs();
    }
}

void TimelineSyncobjManager::quarantineOnHang() {
    if (!inited_ || !lock_) return;
    IOLockLock(lock_);
    quarantined_ = true;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL; ++i) {
        if (slab_.objs[i].occupied) {
            slab_.objs[i].poisoned = true;
            unbindObjFromRoPagesLocked(i);
        }
    }
    if (swQueue_) {
        for (uint32_t i = 0u; i < GARNET_TIMELINE_SWQ_MAX_GLOBAL; ++i) {
            if (swQueue_[i].occupied) {
                swQueue_[i].occupied = false;
                if (swQueuedCount_ > 0u) swQueuedCount_--;
                totalSwCancelled_++;
            }
        }
    }
    __atomic_fetch_add(&waitWakeToken_, 1u, __ATOMIC_RELEASE);
    __atomic_fetch_add(&sigDispatchWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
    IOLockWakeup(lock_, const_cast<uint32_t *>(&waitWakeToken_), /*oneThread=*/false);
    IOLockWakeup(lock_, const_cast<uint32_t *>(&sigDispatchWakeToken_), /*oneThread=*/false);
#endif
    IOLockUnlock(lock_);
    deliverReadyWaiters();
}

void TimelineSyncobjManager::s3Quiesce() {
    if (!inited_ || !lock_) return;
    IOLockLock(lock_);
    s3Quiesced_ = true;
    __atomic_fetch_add(&sigDispatchWakeToken_, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
    IOLockWakeup(lock_, const_cast<uint32_t *>(&sigDispatchWakeToken_), /*oneThread=*/false);
#endif
    IOLockUnlock(lock_);
}

void TimelineSyncobjManager::s3Resume() {
    if (!inited_ || !lock_) return;
    IOLockLock(lock_);
    if (!quarantined_) {
        s3Quiesced_ = false;
    }
    IOLockUnlock(lock_);
    onProgress();
}

TimelineDiagStats TimelineSyncobjManager::diagStats() const {
    TimelineDiagStats st {};
    if (!inited_ || !lock_) return st;
    IOLockLock(lock_);
    st.active_objs             = slab_.active_objs;
    st.active_waiters          = waiters_.active_armed;
    st.in_flight_deliveries    = waiters_.in_flight_deliveries;
    st.queued_sw_jobs          = swQueuedCount_;
    st.total_gpu_waits_emitted = totalGpuWaitsEmitted_;
    st.total_sw_deferred       = totalSwDeferred_;
    st.total_sw_promoted       = totalSwPromoted_;
    st.total_sw_expired        = totalSwExpired_;
    st.total_sw_cancelled      = totalSwCancelled_;
    st.total_waiters_coalesced = waiters_.total_coalesced;
    st.total_waiters_delivered = waiters_.total_delivered;
    st.total_waiters_drained   = waiters_.total_drained_on_close;
    IOLockUnlock(lock_);
    return st;
}

} // namespace timeline
} // namespace amdgpu
