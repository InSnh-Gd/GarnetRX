// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// In-kernel 64-bit monotonic timeline syncobj slab, bounded-DAG GPU wait vs
// per-session software dependency queue (HoL DoS prevention), and Mach async
// notification coalescing with refcounted tombstone drain on clientClose().

#pragma once

#include <stdint.h>

#include "../GarnetNativeABI.h"
#include "amdgpu_gmc.h"
#include "amdgpu_regs.h"
#include "amdgpu_sysmem.h"
#include "timeline_syncobj_pure.h"

#ifdef KERNEL
#include <kern/thread_call.h>
#endif

namespace amdgpu {
namespace timeline {

#ifdef KERNEL
inline constexpr kern_return_t kTlKrNoResources  = kIOReturnNoResources;
inline constexpr kern_return_t kTlKrNotPermitted = kIOReturnNotPermitted;
inline constexpr kern_return_t kTlKrBusy         = kIOReturnBusy;
inline constexpr kern_return_t kTlKrAborted      = kIOReturnAborted;
#else
inline constexpr kern_return_t kTlKrNoResources  = static_cast<kern_return_t>(GARNET_TIMELINE_ERR_NO_RES);
inline constexpr kern_return_t kTlKrNotPermitted = static_cast<kern_return_t>(GARNET_TIMELINE_ERR_NOT_PERM);
inline constexpr kern_return_t kTlKrBusy         = static_cast<kern_return_t>(GARNET_TIMELINE_ERR_BUSY);
inline constexpr kern_return_t kTlKrAborted      = static_cast<kern_return_t>(GARNET_TIMELINE_ERR_ABORTED);
#endif

struct GpuTimelineOp {
    uint64_t wb_gpu_addr;
    uint64_t value;
};

// Resolved hardware dispatch payload passed to the KGQ/KCQ submit callback outside lock_.
struct TimelineHardwareSubmit {
    uint64_t       session_token { 0ull };
    uint32_t       ctx_id        { 0u };
    uint32_t       flags         { 0u };
    uint32_t       fence_handle  { 0u };
    uint32_t       fence_offset  { 0u };
    uint32_t       num_ibs       { 0u };
    uint32_t       num_gpu_waits { 0u };
    uint32_t       num_gpu_sigs  { 0u };
    rdna4n_cs_ib   ibs[RDNA4N_MAX_IBS] {};
    GpuTimelineOp  gpu_waits[RDNA4N_TIMELINE_MAX_DEPS] {};
    GpuTimelineOp  gpu_signals[RDNA4N_TIMELINE_MAX_DEPS] {};
};

// Hardware ring dispatch callback (invoked OUTSIDE TimelineSyncobjManager::lock_).
using TimelineDispatchFn = kern_return_t (*)(void *ctx,
                                             const TimelineHardwareSubmit &job,
                                             uint64_t *outSeqno);

// Mach async notification delivery + reference release callbacks (invoked OUTSIDE lock_).
using TimelineAsyncDeliverFn = void (*)(void *ctx,
                                        const uint64_t asyncRef[8],
                                        kern_return_t status,
                                        uint64_t signaledValue,
                                        uint32_t handleOrObjId);
using TimelineAsyncReleaseFn = void (*)(void *ctx, const uint64_t asyncRef[8]);

// Monotonic clock hook (kernel defaults to clock_get_uptime).
using TimelineClockNsFn = uint64_t (*)(void *ctx);

// Optional VMID-0 TLB flush hook after binding the GART WB page.
using TimelineFlushVmid0Fn = void (*)(void *ctx);

struct DeferredJobDep {
    uint32_t obj_idx { GARNET_TIMELINE_SLOT_NONE };
    uint32_t obj_id  { 0u };
    uint64_t value   { 0ull };
};

struct DeferredSubmitSlot {
    bool                 occupied      { false };
    bool                 dispatching   { false }; // handed to the hardware with the lock dropped
    uint32_t             job_id        { 0u };
    uint64_t             session_token { 0ull };
    uint64_t             deadline_ns   { 0ull };
    uint32_t             ctx_id        { 0u };
    uint32_t             flags         { 0u };
    uint32_t             fence_handle  { 0u };
    uint32_t             fence_offset  { 0u };
    uint32_t             num_ibs       { 0u };
    uint32_t             num_waits     { 0u };
    uint32_t             num_signals   { 0u };
    rdna4n_cs_ib         ibs[RDNA4N_MAX_IBS] {};
    DeferredJobDep       waits[RDNA4N_TIMELINE_MAX_DEPS] {};
    DeferredJobDep       signals[RDNA4N_TIMELINE_MAX_DEPS] {};
};

struct TimelineDiagStats {
    uint32_t active_objs;
    uint32_t active_waiters;
    uint32_t in_flight_deliveries;
    uint32_t queued_sw_jobs;
    uint64_t total_gpu_waits_emitted;
    uint64_t total_sw_deferred;
    uint64_t total_sw_promoted;
    uint64_t total_sw_expired;
    uint64_t total_sw_cancelled;
    uint64_t total_waiters_coalesced;
    uint64_t total_waiters_delivered;
    uint64_t total_waiters_drained;
};

class TimelineSyncobjManager {
public:
    TimelineSyncobjManager() = default;

    kern_return_t init(DeviceContext &dev, GMCContext &gmc,
                       TimelineDispatchFn dispatchFn = nullptr, void *dispatchCtx = nullptr,
                       TimelineFlushVmid0Fn flushFn = nullptr, void *flushCtx = nullptr);
    void shutdown(DeviceContext &dev, GMCContext &gmc);

    void setAsyncHooks(TimelineAsyncDeliverFn deliverFn,
                       TimelineAsyncReleaseFn releaseFn,
                       void *ctx);
    void setClockHook(TimelineClockNsFn fn, void *ctx);

    bool isReady() const;
    bool isQuarantined() const;
    uint64_t wbGpuAddrOfSlot(uint32_t objIdx) const;
    volatile uint64_t *wbCpuPtrOfSlot(uint32_t objIdx) const;

    // ---- Syncobj CRUD, query, signal, sync wait, async wait, export/import ----
    kern_return_t create(uint64_t sessionToken, uint32_t ownerUid,
                         const rdna4n_timeline_create_in &in,
                         rdna4n_timeline_create_out *out);

    kern_return_t destroy(uint64_t sessionToken, uint32_t localHandle);

    kern_return_t query(uint64_t sessionToken, uint32_t localHandle,
                        uint64_t *outValue, uint64_t *outFlags);

    kern_return_t signalCpu(uint64_t sessionToken, uint32_t localHandle,
                            uint64_t value, uint64_t *outNewValue);

    kern_return_t waitSync(uint64_t sessionToken,
                           const rdna4n_timeline_wait_in &in,
                           rdna4n_timeline_wait_out *out);

    // Registers a coalesced Mach async waiter. Sets *outAlreadySignaled = true if the target
    // is already reached (no waiter queued; caller should release its Mach ref).
    kern_return_t registerAsyncWait(uint64_t sessionToken,
                                    uint32_t localHandle,
                                    uint64_t targetValue,
                                    uint64_t flags,
                                    uint64_t portKey,
                                    uint64_t callbackAddr,
                                    uint64_t refcon,
                                    const uint64_t asyncRef[8],
                                    bool *outAlreadySignaled);

    kern_return_t exportHandle(uint64_t sessionToken, uint32_t localHandle,
                               uint64_t *outToken);

    kern_return_t importHandle(uint64_t sessionToken, uint32_t callerUid, bool isAdmin,
                               uint64_t exportToken,
                               uint32_t *outHandle, uint64_t *outValue);

    // Resolves a producer's handle to a shared export token (used by IOSurface shadow fence binding).
    kern_return_t resolveFenceToken(uint64_t sessionToken, uint32_t localHandle,
                                    uint64_t *outExportToken);

    // Inspects a shared producer timeline fence for cross-process IOAccel admission
    // (returns GarnetTimelineProducerFenceState; waits up to waitUnsubmittedNs if the
    // producer is alive and its submit has not yet reached the kernel ring).
    uint32_t inspectProducerFence(uint64_t exportToken, uint64_t targetValue,
                                  uint64_t waitUnsubmittedNs);

    // ---- Bounded-DAG GPU submit vs per-session SW dependency queue ----
    kern_return_t submitTimeline(uint64_t sessionToken,
                                 const void *inBuf, uint32_t inBytes,
                                 rdna4n_cs_timeline_out *out);

    // Safe from n1c_irq_notify() even while gRingLock/gKcqRingLock are held or on irqWorkLoop:
    // never acquires ring/session locks synchronously; schedules async thread_call worker.
    void notifyProgressAsync();

    // Runs outside ring locks and off irqWorkLoop (via thread_call or after signalCpu).
    void onProgress();

    // Per-session 4 KiB read-only shared timeline counter page attachment.
    // Call attachSessionRoPage() in n1c_open() and detach/drain before freeing the page.
    void attachSessionRoPage(uint64_t sessionToken, rdna4n_timeline_ro_page_t *page);
    void detachSessionRoPage(uint64_t sessionToken);

    // Must be called in clientClose() / closeSession() BEFORE tearing down client/session state.
    // Tombstones & drains all pending async waiters, waits for in-flight Mach callbacks to finish,
    // cancels all SW-queued submits for this session, and releases session handles.
    void drainSession(uint64_t sessionToken);

    // Completes in-flight GPU timeline signals wiped by a GFX (0) or KCQ (1) ring reset
    // up to resetSeqno so innocent waiters (e.g. WindowServer) never hang after recovery.
    void completeOnRingReset(uint32_t ringKind, uint64_t resetSeqno);

    void quarantineOnHang();
    void s3Quiesce();
    void s3Resume();

    TimelineDiagStats diagStats() const;

private:
    static constexpr uint32_t kDeliverBatchCap = 16u;
    static constexpr uint32_t kMaxRoSessions   = 256u;
    static constexpr uint16_t kRoSlotNone      = 0xFFFFu;

    struct SessionRoState {
        uint64_t                   session_token;
        rdna4n_timeline_ro_page_t *page;
        uint32_t                   next_gen;
    };

    struct DeliverItem {
        uint32_t      slotIdx;
        uint32_t      objId;
        kern_return_t status;
        uint64_t      value;
        uint64_t      asyncRef[8];
    };

    uint64_t nowNs() const;
    void invalidateHdpIfNeededLocked(bool hwAdvanced);
    void syncAllHwSlotsLocked();
    void writeWbSlotLocked(uint32_t objIdx, uint64_t value);
    SessionRoState *findSessionRoLocked(uint64_t sessionToken);
    void detachSessionRoPageLocked(uint64_t sessionToken);
    void bindHandleRoSlotLocked(uint32_t hi, uint64_t initialValue);
    void unbindHandleRoSlotLocked(uint32_t hi);
    void publishObjValueToRoPagesLocked(uint32_t objIdx, uint64_t value);
    void unbindObjFromRoPagesLocked(uint32_t objIdx);
    bool recordDispatchedSignalLocked(uint32_t objIdx, uint32_t objId, uint64_t sigVal,
                                      uint64_t seqno, uint32_t ringKind, uint32_t nextDepth);
    void deliverReadyWaiters();
    void pumpDeferredJobs();
    bool sessionHasDeferredJobLocked(uint64_t sessionToken) const;
    uint32_t sessionDeferredCountLocked(uint64_t sessionToken) const;
    uint32_t findFreeDeferredSlotLocked() const;
#ifdef KERNEL
    static void progressCallTrampoline(thread_call_param_t p0, thread_call_param_t p1);
#endif

    IOLock        *lock_        { nullptr };
    DeviceContext *dev_         { nullptr };
    bool           inited_      { false };
    bool    quarantined_ { false };
    bool    s3Quiesced_ { false };
#ifdef KERNEL
    thread_call_t progressCall_ { nullptr };
    volatile uint32_t progressCallScheduled_ { 0u };
#endif
    volatile uint32_t progressPending_ { 0u };

    SysMem   wbMem_ {};
    uint64_t wbBus_ { 0ull };
    uint64_t *wbCpu_ { nullptr };

    GarnetTimelineSlab        slab_ {};
    GarnetTimelineWaiterTable waiters_ {};
    DeferredSubmitSlot       *swQueue_ { nullptr };
    SessionRoState           *roSessions_ { nullptr };
    uint16_t                  handleRoSlot_[GARNET_TIMELINE_MAX_GLOBAL * 2u] {};
    uint32_t                  nextJobId_ { 1u };
    uint32_t                  swQueuedCount_ { 0u };

    TimelineDispatchFn     dispatchFn_ { nullptr };
    void                  *dispatchCtx_ { nullptr };
    TimelineAsyncDeliverFn asyncDeliverFn_ { nullptr };
    TimelineAsyncReleaseFn asyncReleaseFn_ { nullptr };
    void                  *asyncCtx_ { nullptr };
    TimelineClockNsFn      clockFn_ { nullptr };
    void                  *clockCtx_ { nullptr };
    TimelineFlushVmid0Fn   flushVmid0Fn_ { nullptr };
    void                  *flushVmid0Ctx_ { nullptr };

    uint64_t totalGpuWaitsEmitted_ { 0ull };
    uint64_t totalSwDeferred_ { 0ull };
    uint64_t totalSwPromoted_ { 0ull };
    uint64_t totalSwExpired_ { 0ull };
    uint64_t totalSwCancelled_ { 0ull };
    uint64_t lastResetSeqno_[2] { 0ull, 0ull };
    uint32_t sigDispatchInFlight_[GARNET_TIMELINE_MAX_GLOBAL] {};
    volatile uint32_t waitWakeToken_ { 0u };
    volatile uint32_t sigDispatchWakeToken_ { 0u };
};

} // namespace timeline
} // namespace amdgpu
