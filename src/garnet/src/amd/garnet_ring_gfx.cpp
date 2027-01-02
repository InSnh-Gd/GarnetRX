// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_ring_gfx.cpp: KGQ GFX ring emission, unified n1c_submit/n1c_wait
// routing (GFX / Compute KCQ / VCN 5.0), user-fence GART slot management,
// IRQ-driven fence wakeups, and lock-free per-session/per-PID GPU busy-time
// accounting.

#include "garnet_submit_internal.hpp"
#include "garnet_trace_ring.hpp"
#include "garnet_trace_ring_pure.h"
#include "mes_kern_gfx.hpp"
#include "garnet_vcn_control_pure.h"
#include "garnet_vcn_ring.h"
#include "../vcn/garnet_jpeg_v5.h"

namespace amdgpu {

namespace {

volatile uint32_t gGfxQosDepthLatch { rdna4native::g2::kGfxQosDepthUnset };
volatile uint64_t gGfxQosLastWsNs   { 0ull };

uint32_t n1c_gfx_qos_depth() {
    uint32_t v = __atomic_load_n(&gGfxQosDepthLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4native::g2::kGfxQosDepthUnset) {
        uint32_t arg = rdna4native::g2::kGfxQosDefaultDepth;
        const bool present = PE_parse_boot_argn("garnet-gfx-depth", &arg, sizeof(arg));
        v = rdna4native::g2::gfx_qos_depth_value(present, arg);
        __atomic_store_n(&gGfxQosDepthLatch, v, __ATOMIC_RELEASE);
    }
    return v;
}

void n1c_gfx_qos_note_ws_submit(uint64_t nowNs) {
    __atomic_store_n(&gGfxQosLastWsNs, nowNs, __ATOMIC_RELEASE);
}

} // namespace

volatile uint64_t *gfx_seq_slot() {
    if (!gCtx || !gCtx->cp.wb_cpu) return nullptr;
    return reinterpret_cast<volatile uint64_t *>(
        static_cast<uint8_t *>(gCtx->cp.wb_cpu) + kWbOffsetNativeSeq);
}

volatile uint64_t *kcq_seq_slot() {
    if (!gCtx || !gCtx->kcq.wb_cpu) return nullptr;
    return reinterpret_cast<volatile uint64_t *>(
        static_cast<uint8_t *>(gCtx->kcq.wb_cpu) + kWbOffsetComputeSeq);
}

uint64_t gfx_seq_read() {
    volatile uint64_t *slot = gfx_seq_slot();
    if (!slot) return __atomic_load_n(&gGfxRetired, __ATOMIC_ACQUIRE);
    sysmem_rmb();
    const uint64_t emitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    const uint64_t sample = retired_clamped(*slot, emitted);
    uint64_t cur = __atomic_load_n(&gGfxRetired, __ATOMIC_RELAXED);
    while (sample > cur &&
           !__atomic_compare_exchange_n(&gGfxRetired, &cur, sample, true,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    return sample > cur ? sample : cur;
}

uint64_t kcq_seq_read() {
    volatile uint64_t *slot = kcq_seq_slot();
    if (!slot) return __atomic_load_n(&gKcqRetired, __ATOMIC_ACQUIRE);
    sysmem_rmb();
    const uint64_t emitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
    const uint64_t sample = retired_clamped(*slot, emitted);
    uint64_t cur = __atomic_load_n(&gKcqRetired, __ATOMIC_RELAXED);
    while (sample > cur &&
           !__atomic_compare_exchange_n(&gKcqRetired, &cur, sample, true,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    return sample > cur ? sample : cur;
}

void ring_note_submit_stamp(uint64_t seqno, uint32_t slot, uint64_t nowNs) {
    auto &e = gSubmitStamps[seqno & (kSubmitStampRing - 1u)];
    __atomic_store_n(&e.activeFlag, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&e.seqno, seqno, __ATOMIC_RELAXED);
    __atomic_store_n(&e.submitNs, nowNs, __ATOMIC_RELAXED);
    __atomic_store_n(&e.sessionSlot, slot, __ATOMIC_RELAXED);
    __atomic_store_n(&e.activeFlag, 1u, __ATOMIC_RELEASE);
}

void n1c_note_session_submit(uint32_t slot, uint32_t sessId, uint64_t nowAbs) {
    if (slot >= kMaxSessions || sessId == 0u) return;
    Session *s = gSlot[slot];
    if (!s || !s->open || s->id != sessId) return;
    __atomic_store_n(&s->lastSubmittedAbsTime, nowAbs, __ATOMIC_RELEASE);
}

void n1c_credit_session_gpu_time(uint32_t slot, uint32_t sessId, uint64_t deltaNs) {
    if (deltaNs == 0ull) return;
    __atomic_fetch_add(&gGpuTotalBusyNs, deltaNs, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gGpuBusyWindowNs, deltaNs, __ATOMIC_RELAXED);
    if (slot >= kMaxSessions || sessId == 0u) return;
    Session *s = gSlot[slot];
    if (!s || !s->open || s->id != sessId) return;
    __atomic_fetch_add(&s->accumulatedGpuTimeNs, deltaNs, __ATOMIC_RELAXED);
}

void account_retired_gfx(uint64_t retiredSeq, uint64_t nowNs) {
    const bool traceOn = trace_ring_enabled();
    (void)garnet_telem::account_retired_ring_traced(
        gGfxAcct, gOwners, retiredSeq, nowNs,
        [](uint32_t slot, uint32_t sessId, uint64_t deltaNs) {
            n1c_credit_session_gpu_time(slot, sessId, deltaNs);
        },
        [traceOn](uint64_t seq, uint32_t slot, uint32_t sessId, uint64_t latNs) {
            if (!traceOn) return;
            uint32_t pid = 0u;
            uint32_t flags = 0u;
            if (slot < kMaxSessions) {
                Session *s = gSlot[slot];
                if (s && s->open && s->id == sessId) {
                    pid = trace_ring::trace_pid_of(s->ownerPid);
                    if (s->ws) flags |= trace_ring::kTraceFlagSubmitWs;
                }
            }
            trace_ring_emit(RDNA4N_TRACE_EV_GFX_RETIRE, 0u, sessId, pid, seq, latNs, 0ull, flags);
        });
}

void account_retired_kcq(uint64_t retiredSeq, uint64_t nowNs) {
    const bool traceOn = trace_ring_enabled();
    (void)garnet_telem::account_retired_ring_traced(
        gKcqAcct, gKcqOwners, retiredSeq, nowNs,
        [](uint32_t slot, uint32_t sessId, uint64_t deltaNs) {
            n1c_credit_session_gpu_time(slot, sessId, deltaNs);
        },
        [traceOn](uint64_t seq, uint32_t slot, uint32_t sessId, uint64_t latNs) {
            if (!traceOn) return;
            uint32_t pid = 0u;
            uint32_t flags = 0u;
            if (slot < kMaxSessions) {
                Session *s = gSlot[slot];
                if (s && s->open && s->id == sessId) {
                    pid = trace_ring::trace_pid_of(s->ownerPid);
                    if (s->ws) flags |= trace_ring::kTraceFlagSubmitWs;
                }
            }
            trace_ring_emit(RDNA4N_TRACE_EV_KCQ_RETIRE, 0u, sessId, pid, seq, latNs, 0ull, flags);
        });
}

// ---- IRQ wait primitives ---------------------------------------------------
bool n1c_irq_wait_enabled(const BringupContext *ctx) {
    uint32_t v = __atomic_load_n(&gIrqWaitLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-irq-wait", &arg, sizeof(arg));
        v = rdna4native::irqwait::latch_value(present, arg);
        __atomic_store_n(&gIrqWaitLatch, v, __ATOMIC_RELEASE);
    }
    if (!ctx) return false;
    return rdna4native::irqwait::active(ctx->wantInterrupts, ctx->ih.enabled,
                                        ctx->ih.enable_cpu_intr,
                                        rdna4native::irqwait::latch_is_on(v));
}

uint64_t n1c_irq_epoch() {
    return __atomic_load_n(&gIrqEpoch, __ATOMIC_ACQUIRE);
}

void n1c_hdp_invalidate_ring(uint32_t ringIdx, uint64_t retired) {
    if (!gCtx || !gCtx->dev || !gCtx->dev->rmmio ||
        gCtx->dev->graphicsPowerQuarantined()) {
        return;
    }
    if (!gHdpInvTracker.needs_invalidate(ringIdx, retired)) return;
    amdgpu_hdp_invalidate(*gCtx->dev);
    gHdpInvTracker.mark_invalidated(ringIdx, retired);
}

void n1c_hdp_invalidate_all(uint64_t gfxRet, uint64_t kcqRet,
                            uint64_t sdmaRet, uint64_t vcnRet) {
    if (!gCtx || !gCtx->dev || !gCtx->dev->rmmio ||
        gCtx->dev->graphicsPowerQuarantined()) {
        return;
    }
    if (!gHdpInvTracker.needs_invalidate_any(gfxRet, kcqRet, sdmaRet, vcnRet)) return;
    amdgpu_hdp_invalidate(*gCtx->dev);
    gHdpInvTracker.mark_invalidated_all(gfxRet, kcqRet, sdmaRet, vcnRet);
}

void n1c_irq_notify() {
    const uint64_t nowNs = n1c_now_ns();
    const uint64_t gfxRet = gfx_seq_read();
    const uint64_t kcqRet = kcq_seq_read();
    account_retired_gfx(gfxRet, nowNs);
    account_retired_kcq(kcqRet, nowNs);
    gSdmaUserRings.pollWbProgress();
    const uint64_t sdmaRet = gSdmaUserRings.globalRetiredSeq();
    const uint64_t vcnRet  = gCtx ? gCtx->vcn.userRetired : 0ull;

    // Invalidate host HDP 7.0 read cache once per newly retired batch strictly
    // BEFORE publishing RO seqno pages or waking waiting userspace threads.
    n1c_hdp_invalidate_all(gfxRet, kcqRet, sdmaRet, vcnRet);

    __atomic_fetch_add(&gIrqEpoch, 1ull, __ATOMIC_RELEASE);
    if (gWaitLock) {
        IOLockLock(gWaitLock);
        n1c_session_seqno_publish_all_irq_locked();
        IOLockWakeup(gWaitLock, const_cast<uint64_t *>(&gIrqEpoch), /*oneThread=*/false);
        IOLockUnlock(gWaitLock);
    }
    // Never run timeline SW-queue dispatch synchronously under gRingLock/gKcqRingLock or on
    // irqWorkLoop; schedule the async thread_call worker instead.
    gTimelineMgr.notifyProgressAsync();
}

void n1c_irq_relax(bool irqOn, uint64_t elapsedNs, uint64_t remainingNs, uint64_t epoch) {
    const auto step = rdna4native::irqwait::next_step(irqOn, elapsedNs, remainingNs);
    if (step.action == rdna4native::irqwait::kActDelay1us) {
        IODelay(1);
        return;
    }
    if (step.action == rdna4native::irqwait::kActSleep1ms || !gWaitLock) {
        IOSleep(1);
        return;
    }
    IOLockLock(gWaitLock);
    if (rdna4native::irqwait::should_sleep_for_epoch(epoch, n1c_irq_epoch())) {
        AbsoluteTime deadline {};
        clock_interval_to_deadline(static_cast<uint32_t>(step.sleepNs), kNanosecondScale, &deadline);
        (void)IOLockSleepDeadline(gWaitLock, const_cast<uint64_t *>(&gIrqEpoch),
                                  deadline, THREAD_ABORTSAFE);
    }
    IOLockUnlock(gWaitLock);
}

bool n1c_rings_busy() {
    if (!gCtx) return false;
    const bool gfxBusy  = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE) > gfx_seq_read();
    const bool kcqBusy  = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE) > kcq_seq_read();
    const bool vcnBusy  = gCtx->vcn.userEmitted != gCtx->vcn.userRetired;
    const bool sdmaBusy = gSdmaUserRings.globalEmittedSeq() > gSdmaUserRings.globalRetiredSeq();
    const bool umqBusy  = gMesUmq.anyQueueBusy();
    const bool mesBusy  = mes_kern_gfx_any_in_flight();
    return gfxBusy || kcqBusy || vcnBusy || sdmaBusy || umqBusy || mesBusy;
}

bool n1c_rings_busy_for_gfxoff() {
    if (!gCtx) return false;
    const bool gfxBusy  = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE) > gfx_seq_read();
    const bool kcqBusy  = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE) > kcq_seq_read();
    const bool vcnBusy  = gCtx->vcn.userEmitted != gCtx->vcn.userRetired;
    const bool sdmaBusy = gSdmaUserRings.globalEmittedSeq() > gSdmaUserRings.globalRetiredSeq();
    const bool umqBusy  = gMesUmq.anyQueueBusyForGfxOff();
    const bool mesBusy  = mes_kern_gfx_any_in_flight();
    return gfxBusy || kcqBusy || vcnBusy || sdmaBusy || umqBusy || mesBusy;
}

bool n1c_kcq_busy() {
    if (!gCtx) return false;
    return (__atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE) > kcq_seq_read()) ||
           gMesUmq.anyComputeQueueBusy();
}

rdna4pwr::UmqActivity n1c_umq_activity() {
    if (gMesUmq.anyComputeQueueBusy()) return rdna4pwr::UmqActivity::Compute;
    return gMesUmq.anyGfxQueueBusy() ? rdna4pwr::UmqActivity::Gfx : rdna4pwr::UmqActivity::None;
}

// ---- Low-level GFX ring write & submit -------------------------------------
// Caller holds ScopedGfxOffGuard OUTSIDE gRingLock.
IOReturn ring_put_locked(const uint32_t *dw, uint32_t n) {
    if (!gCtx || !gCtx->dev || !gCtx->cp.inited || !dw || n == 0u || n > 512u) return kIOReturnNotReady;
    if (pcie_link_lost(*gCtx->dev)) return kIOReturnNotAttached;
    if (!gCtx->dev->gfxoffAwakeForMmio()) return kIOReturnNotReady;
    auto &cp = gCtx->cp;
    const bool irqOn = n1c_irq_wait_enabled(gCtx);
    const uint64_t t0 = n1c_now_ns();
    uint64_t nextLinkProbeNs = garnet_pcie::kSlowWaitProbeUs * 1000ull;
    for (;;) {
        const uint64_t ep = n1c_irq_epoch();
        sysmem_rmb();
        const uint32_t rptr = cp.rptr_cpu ? (*cp.rptr_cpu & cp.ring_ptr_mask) : 0u;
        const uint32_t freeDw = ring_free64(rptr, cp.wptr, cp.ring_ptr_mask);
        if (ring_has_space(freeDw, n)) break;
        if (pcie_link_lost(*gCtx->dev)) return kIOReturnNotAttached;
        if (gCtx->dev->graphicsPowerQuarantined()) return kIOReturnNotReady;
        const uint64_t el = n1c_now_ns() - t0;
        if (el >= nextLinkProbeNs) {
            if (pcie_poll_link_lost(*gCtx->dev)) return kIOReturnNotAttached;
            nextLinkProbeNs += garnet_pcie::kSlowWaitProbeUs * 1000ull;
        }
        if (el >= kWaitCapNs) return kIOReturnBusy;
        n1c_irq_relax(irqOn, el, kWaitCapNs - el, ep);
    }

    if (irqOn && rdna4native::irqwait::has_trailing_release_mem(dw, n)) {
        if (n > 8u) (void)cp_ring_write(cp, dw, n - 8u);
        uint32_t tail[8];
        memcpy(tail, dw + (n - 8u), sizeof(tail));
        tail[2] = rdna4native::irqwait::dw2_with_eop_int(tail[2]);
        (void)cp_ring_write(cp, tail, 8u);
    } else {
        (void)cp_ring_write(cp, dw, n);
    }
    const IOReturn kr = cp_kick_doorbell(*gCtx->dev, cp);
    if (kr == kIOReturnSuccess) {
        __atomic_fetch_add(&gWc, n, __ATOMIC_RELEASE);
    }
    return kr;
}

IOReturn ring_submit_timeline(Session *s, uint32_t vmid, const uint64_t *ibVa, const uint32_t *ibBytes,
                              uint32_t nIbs, bool hasFence, uint64_t fenceAddr,
                              const timeline::GpuTimelineOp *waits, uint32_t nWaits,
                              const timeline::GpuTimelineOp *sigs, uint32_t nSigs,
                              uint64_t *outSeq) {
    if (!s || !outSeq || !gCtx || !gCtx->dev || !gCtx->cp.inited) return kIOReturnNotReady;
    if (nIbs == 0u || nIbs > RDNA4N_MAX_IBS || !vmid_ok(vmid)) return kIOReturnBadArgument;
    if (nWaits > RDNA4N_TIMELINE_MAX_DEPS || nSigs > RDNA4N_TIMELINE_MAX_DEPS) return kIOReturnBadArgument;
    if ((nWaits > 0u && !waits) || (nSigs > 0u && !sigs)) return kIOReturnBadArgument;

    constexpr uint32_t kGfxPktCap = 448u;
    static uint32_t gGfxPktScratch[kGfxPktCap];
    const uint64_t seqAddr = gCtx->cp.wb_bus + kWbOffsetNativeSeq;
    if ((seqAddr & 7ull) != 0ull) return kIOReturnBadArgument;
    if (hasFence && (fenceAddr & 7ull) != 0ull) return kIOReturnBadArgument;

    const uint64_t enterNs = trace_ring_enabled() ? n1c_now_ns() : 0ull;
    uint64_t nextSeq = 0ull;
    uint64_t acceptNs = 0ull;
    {
        ScopedGfxOffGuard gfxGuard(*gCtx->dev);
        if (!gfxGuard.ok()) return gfxGuard.status();
        ScopedLock rl(gRingLock);
        uint32_t *const pkt = gGfxPktScratch;
        if (__atomic_load_n(&s->faulted, __ATOMIC_ACQUIRE) || __atomic_load_n(&s->poisoned, __ATOMIC_ACQUIRE)) {
            return kIOReturnAborted;
        }
        const uint64_t retired = gfx_seq_read();
        const uint64_t prevEmitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_RELAXED);
        nextSeq = prevEmitted + 1ull;

        uint32_t k = 0u;
        // 1. CONTEXT_CONTROL
        pkt[k++] = cp_p3(kP3_CONTEXT_CONTROL, 1u);
        pkt[k++] = 0x80000000u;
        pkt[k++] = 0u;

        // 1b. Pipeline sync before ACQUIRE_MEM(GL2_INV|GLV_INV|GLK_INV): drain prior
        // in-flight KGQ EOP RELEASE_MEM64 so cache invalidations never overlap live CB/DB/PS waves.
        if (prevEmitted > retired) {
            const uint32_t pn = garnet_kgq_emit_pipeline_sync(
                pkt + k, kGfxPktCap - k, seqAddr, prevEmitted, retired);
            if (pn == 0u) return kIOReturnBadArgument;
            k += pn;
        }

        // 2. Bounded-DAG GPU WAIT_REG_MEM64 (only for already-submitted in-flight GPU signals!)
        for (uint32_t i = 0u; i < nWaits; ++i) {
            if (k + GARNET_PM4_WAIT_REG_MEM64_DW > kGfxPktCap) return kIOReturnBadArgument;
            const uint32_t wn = garnet_pm4_wait_reg_mem64(pkt + k, waits[i].wb_gpu_addr, waits[i].value);
            if (wn == 0u) return kIOReturnBadArgument;
            k += wn;
        }
        // Unconditionally invalidate caches in ME + PFP_SYNC_ME before IB execution so PFP
        // cannot run ahead of ME WAIT_REG_MEM64 or ACQUIRE_MEM and always sees prior KCQ writes.
        {
            const uint32_t an = garnet_pm4_acquire_mem_sync(pkt + k, kGfxPktCap - k, false);
            if (an == 0u) return kIOReturnBadArgument;
            k += an;
        }

        // 3. INDIRECT_BUFFER per IB
        for (uint32_t i = 0u; i < nIbs; ++i) {
            if (k + 4u > kGfxPktCap) return kIOReturnBadArgument;
            pkt[k++] = cp_p3(kP3_INDIRECT_BUFFER, 2u);
            pkt[k++] = static_cast<uint32_t>(ibVa[i] & 0xFFFFFFFFull);
            pkt[k++] = static_cast<uint32_t>(ibVa[i] >> 32);
            pkt[k++] = (ibBytes[i] >> 2) | (vmid << 24);
        }

        // 4. Optional user fence
        if (hasFence) {
            if (k + GARNET_PM4_RELEASE_MEM64_DW > kGfxPktCap) return kIOReturnBadArgument;
            k += garnet_pm4_release_mem64(pkt + k, fenceAddr, nextSeq, false);
        }

        // 5. GPU timeline RELEASE_MEM writes (before trailing kernel seqno + EOP IRQ)
        for (uint32_t i = 0u; i < nSigs; ++i) {
            if (k + GARNET_PM4_RELEASE_MEM64_DW > kGfxPktCap) return kIOReturnBadArgument;
            const uint32_t sn = garnet_pm4_release_mem64(pkt + k, sigs[i].wb_gpu_addr, sigs[i].value, false);
            if (sn == 0u) return kIOReturnBadArgument;
            k += sn;
        }

        // 6. Kernel seqno RELEASE_MEM (ring_put_locked enables EOP IRQ when irq_wait is active)
        if (k + GARNET_PM4_RELEASE_MEM64_DW > kGfxPktCap) return kIOReturnBadArgument;
        k += garnet_pm4_release_mem64(pkt + k, seqAddr, nextSeq, false);

        const IOReturn prc = ring_put_locked(pkt, k);
        if (prc != kIOReturnSuccess) return prc;

        // Kick gHang and record owner BEFORE publishing gGfxEmitted so a concurrent
        // hang_poll() on cold start or post-idle never sees nextSeq with stale tProgress.
        const uint64_t kickNs = n1c_now_ns();
        if (enterNs != 0ull && kickNs >= enterNs) acceptNs = kickNs - enterNs;
        rdna4native::g2::owner_note(gOwners, nextSeq, static_cast<uint16_t>(s->slot), s->id,
                                    0ull, static_cast<uint8_t>(vmid), kickNs);
        ring_note_submit_stamp(nextSeq, s->slot, kickNs);
        {
            ScopedLock hl(gHangLock);
            hang_kick(gHang, retired, nextSeq - 1ull, kickNs);
        }
        __atomic_store_n(&gGfxEmitted, nextSeq, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gGfxSubmitCount, 1ull, __ATOMIC_RELAXED);
    }

    // Acquire gVmidLock ONLY after releasing gRingLock (canonical order: gVmidLock -> gRingLock).
    // The VMID stays pinned via beginSubmit() until caller invokes vmid_end_submit().
    if (!s->ws) {
        ScopedLock vl(gVmidLock);
        if (gVmidPool.ownerOf(vmid) == reinterpret_cast<uintptr_t>(s)) {
            gVmidPool.noteSubmit(vmid, rdna4vmid::kDomainGfx, nextSeq);
        }
    }

    uint64_t nowAbs = 0ull;
    clock_get_uptime(&nowAbs);
    n1c_note_session_submit(s->slot, s->id, nowAbs);
    s->lastGfxSeq = nextSeq;
    rdna4native::g2::gfx_qos_note_submit(s->gfxQos, nextSeq);
    n1c_session_seqno_publish_locked(s);
    trace_ring_emit(RDNA4N_TRACE_EV_GFX_SUBMIT, 0u, s->id,
                    trace_ring::trace_pid_of(s->ownerPid), nextSeq,
                    (static_cast<uint64_t>(nIbs) << 32u) | static_cast<uint64_t>(vmid),
                    acceptNs,
                    s->ws ? trace_ring::kTraceFlagSubmitWs : 0u);
    *outSeq = nextSeq;
    return kIOReturnSuccess;
}

IOReturn ring_submit(Session *s, uint32_t vmid, const uint64_t *ibVa, const uint32_t *ibBytes,
                     uint32_t nIbs, bool hasFence, uint64_t fenceAddr, uint64_t *outSeq) {
    return ring_submit_timeline(s, vmid, ibVa, ibBytes, nIbs, hasFence, fenceAddr,
                                nullptr, 0u, nullptr, 0u, outSeq);
}

IOReturn ring_submit_kernel(uint32_t vmid, uint64_t ibVa, uint32_t ibBytes, uint64_t *outSeq) {
    if (!outSeq || !gCtx || !gCtx->dev || !gCtx->cp.inited) return kIOReturnNotReady;
    if (!vmid_ok(vmid)) return kIOReturnBadArgument;
    uint32_t pkt[64] {};
    const uint64_t seqAddr = gCtx->cp.wb_bus + kWbOffsetNativeSeq;
    if ((seqAddr & 7ull) != 0ull) return kIOReturnBadArgument;

    uint64_t nextSeq = 0ull;
    {
        ScopedGfxOffGuard gfxGuard(*gCtx->dev);
        if (!gfxGuard.ok()) return gfxGuard.status();
        ScopedLock rl(gRingLock);
        const uint64_t retired = gfx_seq_read();
        const uint64_t prevEmitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_RELAXED);
        nextSeq = prevEmitted + 1ull;

        const uint32_t n = garnet_kgq_build_kernel_submit(
            pkt, 64u, ibVa, ibBytes, vmid, seqAddr, prevEmitted, retired, nextSeq);
        if (n == 0u) return kIOReturnBadArgument;

        const IOReturn prc = ring_put_locked(pkt, n);
        if (prc != kIOReturnSuccess) return prc;

        const uint64_t kickNs = n1c_now_ns();
        {
            ScopedLock hl(gHangLock);
            hang_kick(gHang, retired, nextSeq - 1ull, kickNs);
        }
        __atomic_store_n(&gGfxEmitted, nextSeq, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gGfxSubmitCount, 1ull, __ATOMIC_RELAXED);
    }
    {
        ScopedLock vl(gVmidLock);
        gVmidPool.noteSubmit(vmid, rdna4vmid::kDomainGfx, nextSeq);
    }
    trace_ring_emit(RDNA4N_TRACE_EV_GFX_SUBMIT, 0u, 0u, 0u, nextSeq, vmid, 1ull,
                    trace_ring::kTraceFlagGfxKernClear);
    *outSeq = nextSeq;
    return kIOReturnSuccess;
}

IOReturn wait_gfx_seq(uint64_t target, uint64_t timeoutNs, uint64_t *outRetired,
                      const bool *abortFlag) {
    const uint64_t startNs = n1c_now_ns();
    const uint64_t capNs = wait_timeout_ns(timeoutNs);
    const bool irqOn = n1c_irq_wait_enabled(gCtx);
    uint64_t nextLinkProbeNs = garnet_pcie::kSlowWaitProbeUs * 1000ull;

    for (;;) {
        const uint64_t epoch = n1c_irq_epoch();
        const uint64_t retired = gfx_seq_read();
        if (outRetired) *outRetired = retired;
        const uint64_t nowNs = n1c_now_ns();
        account_retired_gfx(retired, nowNs);

        if (retired >= target) {
            n1c_hdp_invalidate_ring(kHdpRingGfx, retired);
            ScopedLock hl(gHangLock);
            hang_note(gHang, retired, __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE), nowNs);
            return kIOReturnSuccess;
        }
        if (gCtx && gCtx->dev && pcie_link_lost(*gCtx->dev)) return kIOReturnNotAttached;
        if (n1c_hung()) return kIOReturnAborted;
        if (abortFlag && __atomic_load_n(abortFlag, __ATOMIC_ACQUIRE)) return kIOReturnAborted;

        const uint64_t elapsed = (nowNs >= startNs) ? (nowNs - startNs) : 0ull;
        if (elapsed >= nextLinkProbeNs && gCtx && gCtx->dev) {
            if (pcie_poll_link_lost(*gCtx->dev)) return kIOReturnNotAttached;
            nextLinkProbeNs += garnet_pcie::kSlowWaitProbeUs * 1000ull;
        }
        if (elapsed >= capNs) {
            if (capNs >= 1000000ull) {
                trace_ring_emit(RDNA4N_TRACE_EV_GFX_RETIRE, 0u, 0u, 0u, target, elapsed, 0ull,
                                trace_ring::kTraceFlagRetireTimeout);
            }
            if (capNs >= kWaitCapNs) {
                const uint64_t hangThreshNs = gfx_hang_threshold_ns(retired);
                bool stalled = false;
                {
                    ScopedLock hl(gHangLock);
                    stalled = wait_cap_stalled(gHang, retired, __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE), nowNs, hangThreshNs);
                }
                if (stalled && evict_hung_user_queue("gfx-wait-timeout", 100u)) return kIOReturnTimeout;
                if (stalled) return hang_from_wait(0u, kMaxSessions, 0u, "gfx-wait-timeout");
            }
            return kIOReturnTimeout;
        }
        n1c_irq_relax(irqOn, elapsed, capNs - elapsed, epoch);
    }
}

uint64_t n1c_busy_drain_deadline() {
    static uint32_t latch = rdna4latch::kLatchUnset;
    uint32_t v = __atomic_load_n(&latch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-busy-drain", &arg, sizeof(arg));
        v = rdna4native::irqwait::latch_value(present, arg);
        __atomic_store_n(&latch, v, __ATOMIC_RELEASE);
    }
    return busy_drain_deadline(rdna4native::irqwait::latch_is_on(v), n1c_now_ns());
}

// Wait until a ring reaches target, for as long as it keeps completing work and the
// deadline allows. As with a single wait, a successful queue reset reports a timeout.
// Unless the caller is the suspend itself, a pending suspend ends the wait early.
IOReturn ring_drain(bool compute, uint64_t target, uint64_t deadlineNs, bool suspending) {
    for (;;) {
        const IOReturn rc = compute ? kcq_wait(target, kWaitCapNs, nullptr)
                                    : wait_gfx_seq(target, kWaitCapNs, nullptr);
        if (rc != kIOReturnTimeout) return rc;
        const bool mayWait = !n1c_hung() &&
            (suspending || gPmBarrier.phase() == garnets3::BarrierPhase::Open);
        if (!busy_drain_continues(compute ? kcq_seq_read() : gfx_seq_read(), target, mayWait,
                                  n1c_now_ns(), deadlineNs)) {
            return rc;
        }
    }
}

bool session_work_pending(Session *s) {
    if (s->lastGfxSeq > gfx_seq_read() || s->lastKcqSeq > kcq_seq_read()) return true;
    for (uint64_t &seq : s->sdmaSlotSeq) {
        if (seq == 0ull) continue;
        if (!gSdmaUserRings.isSeqRetired(seq)) return true;
        seq = 0ull;
    }
    return false;
}

IOReturn own_wait(Session *s, uint64_t timeoutNs, uint64_t drainDeadlineNs) {
    if (!s) return kIOReturnBadArgument;
    // Drain all in-flight VCN 5.0 jobs across the session's multi-slot sealed IB ring
    // before allowing bo_free / gem_va / close (handles dual-VCN out-of-order retirement).
    if (gCtx != nullptr) {
        auto waitOneVcn = [&](uint64_t seq) -> IOReturn {
            if (seq == 0ull) return kIOReturnSuccess;
            uint64_t video[3] {};
            const kern_return_t vkr = vcn5::wait_user(*gCtx, seq, s->vcnFaultSeq, timeoutNs, video);
            const bool abortedButDrained = (vkr == kIOReturnAborted) && (seq_raw(video[1]) >= seq);
            if (!abortedButDrained && (vkr != kIOReturnSuccess || video[0] != 0ull)) {
                return (vkr != kIOReturnSuccess) ? vkr : kIOReturnTimeout;
            }
            return kIOReturnSuccess;
        };
        const uint64_t ownVcn = __atomic_load_n(&s->emittedVcn, __ATOMIC_ACQUIRE);
        const IOReturn mainRc = waitOneVcn(ownVcn);
        if (mainRc != kIOReturnSuccess) return mainRc;
        const uint64_t ownJpeg = __atomic_load_n(&s->emittedJpeg, __ATOMIC_ACQUIRE);
        if (ownJpeg != 0ull) {
            uint64_t jout[3] {};
            const kern_return_t jkr = vcn5::wait_jpeg(*gCtx, ownJpeg, s->jpegFaultSeq, timeoutNs, jout);
            const bool jDrained = (jkr == kIOReturnAborted) && (seq_raw(jout[1]) >= ownJpeg);
            if (!jDrained && (jkr != kIOReturnSuccess || jout[0] != 0ull)) {
                return (jkr != kIOReturnSuccess) ? jkr : kIOReturnTimeout;
            }
        }
        for (uint32_t sl = 0u; sl < kVideoIbSlots; ++sl) {
            const uint64_t slotSeq = s->videoIbRing.slot_seq[sl];
            if (slotSeq != 0ull && slotSeq != ownVcn &&
                slotSeq > __atomic_load_n(&gCtx->vcn.userRetired, __ATOMIC_ACQUIRE)) {
                const IOReturn slRc = waitOneVcn(slotSeq);
                if (slRc != kIOReturnSuccess) return slRc;
            }
        }
    }
    if (s->lastGfxSeq > gfx_seq_read()) {
        uint64_t r = 0ull;
        const IOReturn rc = (drainDeadlineNs != 0ull)
            ? ring_drain(false, s->lastGfxSeq, drainDeadlineNs)
            : wait_gfx_seq(s->lastGfxSeq, timeoutNs, &r);
        if (rc != kIOReturnSuccess) return rc;
    }
    if (s->lastKcqSeq > kcq_seq_read()) {
        uint64_t r = 0ull;
        const IOReturn rc = (drainDeadlineNs != 0ull)
            ? ring_drain(true, s->lastKcqSeq, drainDeadlineNs)
            : kcq_wait(s->lastKcqSeq, timeoutNs, &r);
        if (rc != kIOReturnSuccess) return rc;
    }
    if (gCtx && gCtx->dev) {
        const uint64_t timeoutUs = (timeoutNs + 999ull) / 1000ull;
        bool busy = false;
        const IOReturn rc = gSdmaUserRings.waitSlotSeqs(*gCtx->dev, s->sdmaSlotSeq, timeoutUs, &busy);
        if (rc != kIOReturnSuccess) return rc;
        if (busy) return kIOReturnTimeout;
    }
    return kIOReturnSuccess;
}

namespace {

const VaEnt *video_mapping(const Session &session, uint64_t va, uint32_t bytes, uint32_t flags) {
    if (!session.maps || !session.vaOrder || !session.boUsed || !session.bo) return nullptr;
    const uint64_t start = va_strip(va);
    const int slot = va_idx_find_covering(session.maps, session.vaOrder, session.vaCount, start);
    if (slot < 0) return nullptr;
    const VaEnt &map = session.maps[slot];
    if (map.handle == 0u || map.handle >= RDNA4N_MAX_BOS || !session.boUsed[map.handle] ||
        (map.flags & flags) != flags) {
        return nullptr;
    }
    const uint64_t offset = start - map.start;
    return (offset <= map.size && bytes <= map.size - offset) ? &map : nullptr;
}

bool video_write_mapped(void *context, uint64_t address, uint32_t bytes) {
    const auto &session = *static_cast<const Session *>(context);
    const auto *map = video_mapping(session, address, bytes, RDNA4N_VM_PAGE_WRITEABLE);
    return map && !session.bo[map->handle].hro;
}

bool video_read(const Session &session, uint64_t va, uint32_t bytes, uint32_t *copy, uint32_t flags) {
    const auto *map = video_mapping(session, va, bytes, flags);
    if (!map) return false;
    const auto &bo = session.bo[map->handle];
    const uint64_t offset = map->off + (va_strip(va) - map->start);
    if (offset > bo.size || bytes > bo.size - offset || (bytes & 3u) != 0u) return false;
    if (!gCtx || !gCtx->dev) return false;
    auto &dev = *gCtx->dev;
    if (bo.kind == kBoVis) {
        if (bo.mc < gCtx->gmc.vram_start) return false;
        const uint64_t vram = (bo.mc - gCtx->gmc.vram_start) + offset;
        if (!bar0_range_ok(dev, vram, bytes)) return false;
        for (uint32_t word = 0u; word < bytes / 4u; ++word) {
            copy[word] = RBAR0_32(dev, vram + static_cast<uint64_t>(word) * 4ull);
        }
        return true;
    }
    if (bo.kind == kBoGtt || bo.kind == kBoHost) {
        IOMemoryDescriptor *descriptor = (bo.kind == kBoGtt)
                                             ? static_cast<IOMemoryDescriptor *>(bo.gmd)
                                             : bo.hmd;
        return descriptor != nullptr && descriptor->readBytes(offset, copy, bytes) == bytes;
    }
    return false;
}

IOReturn submit_video(Session &session, const void *input, uint32_t ibCount, uint64_t *sequence) {
    if (!gCtx || !gCtx->dev || ibCount == 0u || ibCount > RDNA4N_MAX_IBS) return kIOReturnBadArgument;

    // 4-slot sealed IB staging ring: only wait when the slot being reused is still in flight.
    const uint64_t retiredVcn = __atomic_load_n(&gCtx->vcn.userRetired, __ATOMIC_ACQUIRE);
    const uint64_t faultVcn   = __atomic_load_n(&session.vcnFaultSeq, __ATOMIC_ACQUIRE);
    uint64_t waitSeq = 0ull;
    const uint32_t slot = garnet_vcn_ib_ring_acquire(&session.videoIbRing, retiredVcn, &waitSeq);
    if (waitSeq == 0ull && faultVcn != 0ull && session.videoIbRing.slot_seq[slot] != 0ull) {
        waitSeq = session.videoIbRing.slot_seq[slot];
    }
    if (waitSeq != 0ull) {
        uint64_t status[3] {};
        const kern_return_t waited = vcn5::wait_user(*gCtx, waitSeq, session.vcnFaultSeq, kWaitCapNs, status);
        if (waited != kIOReturnSuccess) return waited;
        if (status[0] != 0ull) return kIOReturnBusy;
        session.videoIbRing.slot_seq[slot] = 0ull;
    }

    vcn5::IbRange ranges[RDNA4N_MAX_IBS] {};
    for (uint32_t index = 0u; index < ibCount; ++index) {
        cs_ib(input, index, &ranges[index].address, &ranges[index].bytes);
    }

    constexpr uint64_t arenaBaseVa  = 0x2000ull;
    constexpr size_t   arenaBytes   = static_cast<size_t>(kVideoIbPages) * kPage;
    constexpr size_t   arenaWords   = arenaBytes / sizeof(uint32_t);
    constexpr size_t   scratchBytes = static_cast<size_t>(kVideoArenaPages) * kPage;
    constexpr uint32_t totalPages   = kVideoIbSlots * kVideoArenaPages;
    const uint64_t     ibVa         = garnet_vcn_ib_slot_base_va(arenaBaseVa, slot, kVideoArenaPages, kPage);
    const uint64_t     vp9ProbVa    = ibVa + arenaBytes;
    static_assert(arenaBaseVa + static_cast<uint64_t>(totalPages) * kPage <= kVaFirst,
                  "4-slot VCN sealed arena must sit below user VA floor");
    static_assert(vcn5::kVp9TableBytes <= static_cast<size_t>(kVideoProbPages) * kPage,
                  "VP9 probability staging fits in kVideoProbPages");

    if (!session.videoIbScratch) {
        session.videoIbScratch = static_cast<uint32_t *>(IOMalloc(scratchBytes));
        if (!session.videoIbScratch) return kIOReturnNoMemory;
        memset(session.videoIbScratch, 0, scratchBytes);
        session.videoIbPrevUsedWords = 0u;
        session.videoIbPrevTailWord  = static_cast<uint32_t>(arenaWords);
        session.videoProbDirty       = false;
    } else {
        if (session.videoIbPrevUsedWords != 0u) {
            memset(session.videoIbScratch, 0, static_cast<size_t>(session.videoIbPrevUsedWords) * sizeof(uint32_t));
        }
        if (session.videoIbPrevTailWord < arenaWords) {
            memset(session.videoIbScratch + session.videoIbPrevTailWord, 0,
                   (arenaWords - session.videoIbPrevTailWord) * sizeof(uint32_t));
        }
        if (session.videoProbDirty) {
            memset(session.videoIbScratch + arenaWords, 0, vcn5::kVp9TableBytes);
            session.videoProbDirty = false;
        }
        session.videoIbPrevUsedWords = 0u;
        session.videoIbPrevTailWord  = static_cast<uint32_t>(arenaWords);
    }

    uint32_t *copy = session.videoIbScratch;
    uint32_t *vp9ProbWords = copy + arenaWords;
    const vcn5::IbMappings mappings {
        [](void *context, uint64_t va, uint32_t bytes, uint32_t *dest) {
            return video_read(*static_cast<const Session *>(context), va, bytes, dest, kIbNeedFlags);
        },
        [](void *context, uint64_t va, uint32_t bytes, uint32_t *dest) {
            return video_read(*static_cast<const Session *>(context), va, bytes, dest, RDNA4N_VM_PAGE_READABLE);
        },
        video_write_mapped,
        [](void *context, uint64_t va, uint32_t bytes) {
            const auto &owner = *static_cast<const Session *>(context);
            const auto *map = video_mapping(owner, va, bytes, RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE);
            return map && !owner.bo[map->handle].hro;
        },
        &session,
        [](void *context, uint64_t va, uint32_t bytes) {
            const auto &owner = *static_cast<const Session *>(context);
            return video_mapping(owner, va, bytes, RDNA4N_VM_PAGE_READABLE) != nullptr;
        },
    };

    vcn5::BatchUsage usage {};
    size_t tailWord = arenaWords;
    vcn5::Vp9ProbStaging vp9Prob { vp9ProbWords, vp9ProbVa, false };
    const size_t words = vcn5::stage_video_ibs(
        ranges, ibCount, copy, arenaWords, ibVa,
        vcn5::kValidatedUserEngines, mappings, usage, &tailWord, &vp9Prob);
    if (words == 0u) {
        memset(copy, 0, scratchBytes);
        return kIOReturnBadArgument;
    }
    session.videoIbPrevUsedWords = static_cast<uint32_t>(words);
    session.videoIbPrevTailWord  = static_cast<uint32_t>(tailWord);
    session.videoProbDirty       = vp9Prob.used;

    if (session.videoIbPa[0][0] == 0ull) {
        const IOReturn idleRc = own_wait(&session, kWaitCapNs);
        if (idleRc != kIOReturnSuccess) return idleRc;

        uint32_t mapped = kOk;
        auto clearSlotPas = [&]() {
            for (uint32_t sl = 0u; sl < kVideoIbSlots; ++sl) {
                for (uint32_t i = 0u; i < kVideoIbPages; ++i) session.videoIbPa[sl][i] = 0ull;
                session.videoProbPa[sl] = 0ull;
            }
        };
        PtMem memory { &session };
        {
            ScopedLock vp(gVramPoolLock);
            const PtSnap snap = memory.snapshot();
            for (uint32_t sl = 0u; sl < kVideoIbSlots && mapped == kOk; ++sl) {
                for (uint32_t i = 0u; i < kVideoIbPages; ++i) {
                    session.videoIbPa[sl][i] = memory.alloc_page();
                    if (session.videoIbPa[sl][i] == 0ull) { mapped = kNoMemory; break; }
                }
                if (mapped == kOk) {
                    session.videoProbPa[sl] = memory.alloc_page();
                    if (session.videoProbPa[sl] == 0ull) mapped = kNoMemory;
                }
                if (mapped == kOk) {
                    const uint64_t slotIbVa =
                        garnet_vcn_ib_slot_base_va(arenaBaseVa, sl, kVideoArenaPages, kPage);
                    mapped = pt_map_pages(session.rootPa, slotIbVa, kVideoIbPages,
                                          session.videoIbPa[sl], kPteFlagsRwx & ~kPteWrite, memory);
                    if (mapped == kOk) {
                        mapped = pt_map_pages(session.rootPa, slotIbVa + arenaBytes, kVideoProbPages,
                                              &session.videoProbPa[sl], kPteFlagsRwx, memory);
                    }
                }
            }
            if (mapped != kOk) {
                // Clear finished slots first: their leaves may sit in an older table that stays.
                pt_unmap(session.rootPa, arenaBaseVa, totalPages, memory);
                memory.rollback(snap, session.rootPa, arenaBaseVa, totalPages);
                memory.hold_rollback();
                clearSlotPas();
            }
            storeFence();
        }
        (void)gmc_hdp_flush(*gCtx->dev);
        if (mapped == kOk) {
            const IOReturn flRc = session_flush_if_bound(&session);
            if (flRc != kIOReturnSuccess) {
                ScopedLock vp(gVramPoolLock);
                pt_unmap(session.rootPa, arenaBaseVa, totalPages, memory);
                clearSlotPas();
                return flRc;
            }
        } else {
            session_settle_rollback(&session, memory);
            return static_cast<IOReturn>(mapped);
        }
    }

    const uint32_t lowBytes  = static_cast<uint32_t>(words * sizeof(*copy));
    const uint32_t highStart = static_cast<uint32_t>(tailWord * sizeof(*copy));
    const auto *copyBytes = reinterpret_cast<const uint8_t *>(copy);
    for (uint32_t page = 0u; page < kVideoIbPages; ++page) {
        const auto spans = garnet_vcn_arena_page_spans(
            page, static_cast<uint32_t>(kPage), lowBytes, highStart, static_cast<uint32_t>(arenaBytes));
        for (uint32_t si = 0u; si < spans.count; ++si) {
            const uint64_t dstOff = (session.videoIbPa[slot][page] - gCtx->gmc.vram_base_offset) + spans.off[si];
            if (!bar0_range_ok(*gCtx->dev, dstOff, spans.len[si])) return kIOReturnNoSpace;
            bar0_memcpy_to_vram(*gCtx->dev, dstOff,
                                copyBytes + static_cast<size_t>(page) * kPage + spans.off[si],
                                spans.len[si]);
        }
    }
    if (vp9Prob.used) {
        const uint64_t probOff = session.videoProbPa[slot] - gCtx->gmc.vram_base_offset;
        if (!bar0_range_ok(*gCtx->dev, probOff, vcn5::kVp9TableBytes)) return kIOReturnNoSpace;
        bar0_memcpy_to_vram(*gCtx->dev, probOff, vp9ProbWords, vcn5::kVp9TableBytes);
    }
    storeFence();
    (void)gmc_hdp_flush(*gCtx->dev);

    vcn5::UserIb uib { ibVa, static_cast<uint32_t>(words) };
    uint64_t vcnSeq = 0ull;
    const kern_return_t vkr = vcn5::submit_user(
        *gCtx, reinterpret_cast<uintptr_t>(&session), session.appKey, session.rootPa, session.tlbSeq,
        uib, usage, session.vcnInstMask, vcnSeq, session.vcnFaultSeq, session.slot, session.id, nullptr,
        trace_ring::trace_pid_of(session.ownerPid));
    if (vkr == kIOReturnSuccess) {
        garnet_vcn_ib_ring_commit(&session.videoIbRing, slot, vcnSeq);
        __atomic_store_n(&session.emittedVcn, vcnSeq, __ATOMIC_RELEASE);
        session.lastVcnSeq = seq_with_vcn(vcnSeq);
        *sequence = session.lastVcnSeq;
    }
    return vkr;
}

IOReturn submit_jpeg_user(Session &session, const void *input, uint32_t ibCount, uint64_t *sequence) {
    if (!gCtx || !gCtx->dev || ibCount != 1u) return kIOReturnBadArgument;
    uint64_t userIbVa = 0ull;
    uint32_t userIbBytes = 0u;
    cs_ib(input, 0u, &userIbVa, &userIbBytes);

    const vcn5::IbMappings mappings {
        [](void *context, uint64_t va, uint32_t bytes, uint32_t *dest) {
            return video_read(*static_cast<const Session *>(context), va, bytes, dest, kIbNeedFlags);
        },
        [](void *context, uint64_t va, uint32_t bytes, uint32_t *dest) {
            return video_read(*static_cast<const Session *>(context), va, bytes, dest, RDNA4N_VM_PAGE_READABLE);
        },
        video_write_mapped,
        [](void *context, uint64_t va, uint32_t bytes) {
            const auto &owner = *static_cast<const Session *>(context);
            const auto *map = video_mapping(owner, va, bytes, RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE);
            return map && !owner.bo[map->handle].hro;
        },
        &session,
        [](void *context, uint64_t va, uint32_t bytes) {
            const auto &owner = *static_cast<const Session *>(context);
            return video_mapping(owner, va, bytes, RDNA4N_VM_PAGE_READABLE) != nullptr;
        },
    };

    uint32_t staged[GARNET_JPEG5_MAX_IB_DWORDS] {};
    const size_t dwords = amdgpu::jpeg5::stage_jpeg5_ib(
        {userIbVa, userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, mappings, nullptr);
    if (dwords == 0u) return kIOReturnBadArgument;

    const size_t padded = amdgpu::jpeg5::pad_jpeg5_ib(staged, dwords, GARNET_JPEG5_MAX_IB_DWORDS);
    if (padded == 0u) return kIOReturnBadArgument;
    uint64_t jpegSeq = 0ull;
    const kern_return_t jkr = vcn5::submit_jpeg(
        *gCtx, reinterpret_cast<uintptr_t>(&session), session.rootPa, session.tlbSeq,
        staged, static_cast<uint32_t>(padded), jpegSeq);
    if (jkr == kIOReturnSuccess) {
        __atomic_store_n(&session.emittedJpeg, jpegSeq, __ATOMIC_RELEASE);
        *sequence = seq_with_jpeg(jpegSeq);
    }
    return jkr;
}

} // namespace

// ---- User-fence address resolution -----------------------------------------
static IOReturn resolve_fence_locked(Session *s, uint32_t handle, uint32_t offset, uint64_t *outAddr) {
    if (!s || !outAddr || handle == 0u || handle >= RDNA4N_MAX_BOS || !s->boUsed[handle]) {
        return kIOReturnNotFound;
    }
    const Bo &b = s->bo[handle];
    if (!cs_fence_in_bo(offset, b.size)) return kIOReturnBadArgument;
    if (b.kind == kBoVis || b.kind == kBoHi) {
        *outAddr = fence_addr_vram(b.mc, offset);
        return kIOReturnSuccess;
    }
    if (b.kind == kBoGtt && b.hpages != nullptr && s->fWindowMc != 0ull && gCtx && gCtx->dev) {
        const uint32_t pageIdx = offset >> kPageShift;
        if (pageIdx >= b.pageCount) return kIOReturnBadArgument;
        bool isNew = false;
        const int slot = fence_slot_pick(s->fSlots, RDNA4N_FENCE_SLOTS, handle, pageIdx, &isNew);
        if (slot < 0) return kIOReturnNoResources;
        const uint64_t slotMc = s->fWindowMc + static_cast<uint64_t>(slot) * kPage;
        if (isNew) {
            const IOReturn prc = gart_write_pte(slotMc, b.hpages[pageIdx]);
            if (prc != kIOReturnSuccess) return prc;
            s->fSlots[slot] = FenceSlot{ handle, pageIdx, 1u };
        }
        *outAddr = fence_addr_gtt(s->fWindowMc, static_cast<uint32_t>(slot), offset);
        return kIOReturnSuccess;
    }
    return kIOReturnNotPermitted;
}

// ---- Unified n1c_submit (GFX / Compute KCQ / VCN 5.0) ----------------------
IOReturn n1c_submit(const N1cRef &ref, const void *inBuf, uint32_t inBytes, uint64_t *seqOut) {
    if (!seqOut) return kIOReturnBadArgument;
    *seqOut = 0ull;

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    const bool allowCompute = n1c_async_compute_on();
    const bool allowVcn = (gCtx != nullptr) && (vcn5::submit_mask(*gCtx) != 0u);
    const bool allowJpeg = (gCtx != nullptr) && (vcn5::jpeg_submit_mask(*gCtx) != 0u);
    CsView v {};
    const uint32_t prc = cs_parse(inBuf, inBytes, &v, allowCompute, allowVcn, allowJpeg);
    if (prc != kOk) return static_cast<IOReturn>(prc);

    // Hint idle-DPM asynchronously before taking Session::lock so app/compute
    // submits refresh gIdleDpmLastActNs and wake Low -> Auto without blocking.
    if (const Session *peek = (ref.slot < kMaxSessions)
                                  ? __atomic_load_n(&gSlot[ref.slot], __ATOMIC_ACQUIRE)
                                  : nullptr;
        peek != nullptr && __atomic_load_n(&peek->open, __ATOMIC_ACQUIRE)) {
        const bool wsPeek = __atomic_load_n(&peek->ws, __ATOMIC_ACQUIRE);
        const uint32_t gfxActPct = smu_idle_dpm_cached_gfx_activity_pct();
        smu_idle_dpm_note_activity(/*canBlock=*/false,
                                   rdna4pwr::idle_dpm_submit_heavy(v.ipType, wsPeek, gfxActPct),
                                   wsPeek && v.ipType == RDNA4N_HW_IP_GFX);
    }

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;

    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess || !gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return gateRc != kIOReturnSuccess ? gateRc : kIOReturnNotReady;
    }
    if (!id_live(s->ctxUsed, RDNA4N_MAX_CTX, v.ctx)) {
        IOLockUnlock(s->lock);
        return kIOReturnNotFound;
    }

    // Per-client GFX ring-depth QoS and G5 credit scheduling.
    // Exempt VCN submits: VCN0 is an independent hardware engine that does not touch the GFX ring.
    const uint64_t nowNs = n1c_now_ns();
    if (s->ws) {
        if (v.ipType == RDNA4N_HW_IP_GFX) {
            n1c_gfx_qos_note_ws_submit(nowNs);
        }
        g5_note_ws_submit(nowNs);
    } else {
        if (v.ipType == RDNA4N_HW_IP_GFX) {
            const uint32_t maxDepth = n1c_gfx_qos_depth();
            const bool wsActive = rdna4native::g2::gfx_qos_ws_active(
                __atomic_load_n(&gWsSlot, __ATOMIC_ACQUIRE) < kMaxSessions,
                __atomic_load_n(&gGfxQosLastWsNs, __ATOMIC_ACQUIRE), nowNs);
            const uint64_t qosTarget = rdna4native::g2::gfx_qos_wait_target(
                s->gfxQos, gfx_seq_read(), maxDepth, s->ws, true, wsActive);
            if (qosTarget != 0ull) {
                const bool *faultFlag = &s->faulted;
                // Drop Session::lock (Rank 1) before waiting; hold zero locks across EOP wait.
                IOLockUnlock(s->lock);
                uint64_t waitedRet = 0ull;
                const IOReturn qrc = wait_gfx_seq(
                    qosTarget, rdna4native::g2::kGfxQosMaxWaitNs, &waitedRet, faultFlag);
                if (qrc == kIOReturnAborted) return kIOReturnAborted;
                s = session_acquire(ref);
                if (!s) return kIOReturnNotOpen;
                const IOReturn reGateRc = gpu_gate(s);
                if (reGateRc != kIOReturnSuccess || !gCtx || !gCtx->dev) {
                    IOLockUnlock(s->lock);
                    return reGateRc != kIOReturnSuccess ? reGateRc : kIOReturnNotReady;
                }
                if (!id_live(s->ctxUsed, RDNA4N_MAX_CTX, v.ctx)) {
                    IOLockUnlock(s->lock);
                    return kIOReturnNotFound;
                }
            }
        }
        if (v.ipType != RDNA4N_HW_IP_VCN_UNIFIED && s->isApp && g5_on() &&
            !g5_credit_check(s, n1c_now_ns())) {
            IOLockUnlock(s->lock);
            return kIOReturnBusy;
        }
    }

    // Validate every IB VA against the session's VA table (using 4-entry MRU cache).
    uint64_t ibVa[RDNA4N_MAX_IBS] {};
    uint32_t ibBytes[RDNA4N_MAX_IBS] {};
    for (uint32_t i = 0u; i < v.nIbs; ++i) {
        cs_ib(inBuf, i, &ibVa[i], &ibBytes[i]);
        const uint64_t stripped = va_strip(ibVa[i]);
        if (!session_exec_covered_mru(s, stripped, ibBytes[i])) {
            IOLockUnlock(s->lock);
            return kIOReturnNotPermitted;
        }
    }

    // VCN-decoupled lock-free compute-power hint (idle-DPM hinted unlocked above).
    const bool videoSession = (s->emittedVcn != 0ull);
    if (rdna4cpw::should_note_compute_submit(v.ipType, s->ws, videoSession)) {
        compute_power_note_kcq_submit(v.ipType == RDNA4N_HW_IP_COMPUTE);
    }

    if (v.ipType == RDNA4N_HW_IP_VCN_UNIFIED) {
        if (s->ws) {
            IOLockUnlock(s->lock);
            return kIOReturnNotPrivileged;
        }
        if ((v.flags & RDNA4N_CS_HAS_FENCE) != 0u) {
            IOLockUnlock(s->lock);
            return kIOReturnUnsupported;
        }
        const IOReturn vrc = submit_video(*s, inBuf, v.nIbs, seqOut);
        IOLockUnlock(s->lock);
        return vrc;
    }

    if (v.ipType == RDNA4N_HW_IP_VCN_JPEG) {
        if (s->ws) {
            IOLockUnlock(s->lock);
            return kIOReturnNotPrivileged;
        }
        if ((v.flags & RDNA4N_CS_HAS_FENCE) != 0u) {
            IOLockUnlock(s->lock);
            return kIOReturnUnsupported;
        }
        const IOReturn jrc = submit_jpeg_user(*s, inBuf, v.nIbs, seqOut);
        IOLockUnlock(s->lock);
        return jrc;
    }

    uint32_t vmid = 0u;
    const IOReturn brc = vmid_bind_for_submit(s, &vmid);
    if (brc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        return brc;
    }

    bool hasFence = (v.flags & RDNA4N_CS_HAS_FENCE) != 0u;
    uint64_t fenceAddr = 0ull;
    if (hasFence) {
        const IOReturn frc = resolve_fence_locked(s, v.fenceHandle, v.fenceOffset, &fenceAddr);
        if (frc != kIOReturnSuccess) {
            vmid_end_submit(s, vmid);
            IOLockUnlock(s->lock);
            return frc;
        }
    }

    uint64_t emittedSeq = 0ull;
    IOReturn src = kIOReturnSuccess;
    if (v.ipType == RDNA4N_HW_IP_COMPUTE) {
        src = kcq_submit(s, vmid, ibVa, ibBytes, v.nIbs, hasFence, fenceAddr, &emittedSeq);
    } else {
        src = ring_submit(s, vmid, ibVa, ibBytes, v.nIbs, hasFence, fenceAddr, &emittedSeq);
    }
    // Release the VMID in-flight pin after noteSubmit() has recorded the fence (or on failure).
    vmid_end_submit(s, vmid);

    if (src == kIOReturnSuccess) {
        *seqOut = emittedSeq;
    }
    IOLockUnlock(s->lock);
    return src;
}

kern_return_t n1c_dispatch_timeline_hw_job(void *,
                                           const timeline::TimelineHardwareSubmit &job,
                                           uint64_t *outSeqno) {
    if (!outSeqno || job.num_ibs == 0u || job.num_ibs > RDNA4N_MAX_IBS) return kIOReturnBadArgument;
    *outSeqno = 0ull;

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    const bool allowCompute = n1c_async_compute_on();
    const bool allowSdma = gSdmaUserRings.activeSlots() > 0u;
    const uint32_t acceptedIbFlags =
        RDNA4N_IB_FLAG_PREAMBLE | RDNA4N_IB_FLAG_PREEMPT | RDNA4N_IB_FLAG_TC_WB_NOT_INVALIDATE;
    const uint32_t unsupportedIbFlags = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 6);

    uint32_t batchIp = 0xFFFFFFFFu;
    uint64_t ibVa[RDNA4N_MAX_IBS] {};
    uint32_t ibBytes[RDNA4N_MAX_IBS] {};
    for (uint32_t i = 0u; i < job.num_ibs; ++i) {
        const auto &rec = job.ibs[i];
        if (rec._pad != 0u) return kIOReturnBadArgument;
        if ((rec.flags & unsupportedIbFlags) != 0u) return kIOReturnUnsupported;
        if ((rec.flags & ~acceptedIbFlags) != 0u) return kIOReturnBadArgument;
        if (rec.ib_bytes == 0u || (rec.ib_bytes & 3u) != 0u || (rec.ib_bytes >> 2) > 0xFFFFFu) {
            return kIOReturnBadArgument;
        }
        if (!va_is_canonical(rec.va_start) || (rec.va_start & 3ull) != 0ull) return kIOReturnBadArgument;
        if (rec.ip_type == RDNA4N_HW_IP_SDMA && (rec.va_start & 31ull) != 0ull) {
            return kIOReturnBadArgument;
        }
        if (rec.ip_instance != 0u || rec.ring != 0u) return kIOReturnBadArgument;
        const bool ipOk = (rec.ip_type == RDNA4N_HW_IP_GFX) ||
                          (allowCompute && rec.ip_type == RDNA4N_HW_IP_COMPUTE) ||
                          (allowSdma && rec.ip_type == RDNA4N_HW_IP_SDMA);
        if (!ipOk) return kIOReturnBadArgument;
        if (rec.ip_type == RDNA4N_HW_IP_SDMA &&
            (job.num_ibs > GARNET_SDMA_MAX_IBS_PER_SUBMIT ||
             job.num_gpu_waits > GARNET_SDMA_MAX_WAIT_DEPS ||
             job.num_gpu_sigs > GARNET_SDMA_MAX_WAIT_DEPS)) {
            return kIOReturnBadArgument;
        }
        if (batchIp == 0xFFFFFFFFu) batchIp = rec.ip_type;
        else if (rec.ip_type != batchIp) return kIOReturnBadArgument;
        ibVa[i]    = rec.va_start;
        ibBytes[i] = rec.ib_bytes;
    }

    N1cRef ref {};
    ref.slot = static_cast<uint32_t>(job.session_token >> 32);
    ref.id   = static_cast<uint32_t>(job.session_token & 0xFFFFFFFFull);
    if (const Session *peek = (ref.slot < kMaxSessions)
                                  ? __atomic_load_n(&gSlot[ref.slot], __ATOMIC_ACQUIRE)
                                  : nullptr;
        peek != nullptr && __atomic_load_n(&peek->open, __ATOMIC_ACQUIRE)) {
        const bool wsPeek = __atomic_load_n(&peek->ws, __ATOMIC_ACQUIRE);
        const uint32_t gfxActPct = smu_idle_dpm_cached_gfx_activity_pct();
        smu_idle_dpm_note_activity(/*canBlock=*/false,
                                   rdna4pwr::idle_dpm_submit_heavy(batchIp, wsPeek, gfxActPct),
                                   wsPeek && batchIp == RDNA4N_HW_IP_GFX);
    }
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;

    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess || !gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return gateRc != kIOReturnSuccess ? gateRc : kIOReturnNotReady;
    }
    if (!id_live(s->ctxUsed, RDNA4N_MAX_CTX, job.ctx_id)) {
        IOLockUnlock(s->lock);
        return kIOReturnNotFound;
    }
    for (uint32_t i = 0u; i < job.num_ibs; ++i) {
        if (!session_exec_covered_mru(s, va_strip(ibVa[i]), ibBytes[i])) {
            IOLockUnlock(s->lock);
            return kIOReturnNotPermitted;
        }
    }
    if (batchIp == RDNA4N_HW_IP_SDMA) {
        for (uint32_t i = 0u; i < job.num_gpu_waits; ++i) {
            const uint64_t addr = job.gpu_waits[i].wb_gpu_addr;
            if (addr == 0ull || (addr & 7ull) != 0ull) {
                IOLockUnlock(s->lock);
                return kIOReturnBadArgument;
            }
        }
        for (uint32_t i = 0u; i < job.num_gpu_sigs; ++i) {
            const uint64_t addr = job.gpu_signals[i].wb_gpu_addr;
            if (addr == 0ull || (addr & 7ull) != 0ull) {
                IOLockUnlock(s->lock);
                return kIOReturnBadArgument;
            }
        }
    }

    if (s->ws && batchIp == RDNA4N_HW_IP_GFX) {
        n1c_gfx_qos_note_ws_submit(n1c_now_ns());
    }

    const bool videoSession = (s->emittedVcn != 0ull);
    if (rdna4cpw::should_note_compute_submit(batchIp, s->ws, videoSession)) {
        compute_power_note_kcq_submit(batchIp == RDNA4N_HW_IP_COMPUTE);
    }

    const bool hasFence = (job.flags & RDNA4N_CS_HAS_FENCE) != 0u;
    uint64_t fenceAddr = 0ull;
    if (hasFence) {
        const IOReturn frc = resolve_fence_locked(s, job.fence_handle, job.fence_offset, &fenceAddr);
        if (frc != kIOReturnSuccess) {
            IOLockUnlock(s->lock);
            return frc;
        }
    }

    uint32_t vmid = 0u;
    const IOReturn brc = vmid_bind_for_submit(s, &vmid);
    if (brc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        return brc;
    }

    uint64_t emittedSeq = 0ull;
    IOReturn src = kIOReturnSuccess;
    if (batchIp == RDNA4N_HW_IP_SDMA) {
        const uint64_t tok = make_session_token(ref);
        sdma_user::CrossQueueFenceMap fenceMap {};
        fenceMap.fence_gpu_addr[GARNET_RING_KIND_GFX] =
            gCtx->cp.wb_cpu ? (gCtx->cp.wb_bus + kWbOffsetNativeSeq) : 0ull;
        fenceMap.fence_gpu_addr[GARNET_RING_KIND_COMPUTE] =
            gCtx->kcq.wb_cpu ? (gCtx->kcq.wb_bus + kWbOffsetComputeSeq) : 0ull;
        fenceMap.fence_gpu_addr[GARNET_RING_KIND_VCN] = 0ull;
        fenceMap.fence_gpu_addr[GARNET_RING_KIND_SDMA] = 0ull;
        fenceMap.emitted_by_ring[GARNET_RING_KIND_GFX] =
            __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        fenceMap.retired_by_ring[GARNET_RING_KIND_GFX] = gfx_seq_read();
        fenceMap.emitted_by_ring[GARNET_RING_KIND_COMPUTE] =
            __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
        fenceMap.retired_by_ring[GARNET_RING_KIND_COMPUTE] = kcq_seq_read();
        fenceMap.emitted_by_ring[GARNET_RING_KIND_VCN] = gCtx->vcn.userEmitted;
        fenceMap.retired_by_ring[GARNET_RING_KIND_VCN] = gCtx->vcn.userRetired;
        fenceMap.user_fence_gpu_va = fenceAddr;

        garnet_sdma_submit_in req {};
        req.abi = RDNA4N_ABI_VERSION;
        req.ctx_id = job.ctx_id;
        req.slot_index = GARNET_SDMA_SLOT_ANY;
        req.num_ibs = job.num_ibs;
        req.flags = hasFence ? GARNET_SDMA_SUBMIT_F_HAS_FENCE : 0u;

        garnet_sdma_submit_out gout {};
        kern_return_t sdr = kIOReturnSuccess;
        if (job.num_gpu_waits > 0u || job.num_gpu_sigs > 0u) {
            GarnetSdmaTimelineBatch const tb = [&]() {
                GarnetSdmaTimelineBatch b {};
                b.active = true;
                b.num_waits = job.num_gpu_waits;
                b.num_signals = job.num_gpu_sigs;
                for (uint32_t i = 0u; i < job.num_gpu_waits; ++i) {
                    b.waits[i] = GarnetSdmaTimelineOp{
                        job.gpu_waits[i].wb_gpu_addr, job.gpu_waits[i].value };
                }
                for (uint32_t i = 0u; i < job.num_gpu_sigs; ++i) {
                    b.signals[i] = GarnetSdmaTimelineOp{
                        job.gpu_signals[i].wb_gpu_addr, job.gpu_signals[i].value };
                }
                return b;
            }();
            sdma_user::sdma_timeline_set_thread_batch(tb);
            sdr = gSdmaUserRings.submitAsyncIb(
                *gCtx->dev, gCtx->gmc, tok, vmid, req, job.ibs, fenceMap, &gout);
            sdma_user::sdma_timeline_clear_thread_batch();
        } else {
            sdr = gSdmaUserRings.submitAsyncIb(
                *gCtx->dev, gCtx->gmc, tok, vmid, req, job.ibs, fenceMap, &gout);
        }

        if (sdr == kIOReturnSuccess) {
            const uint64_t rawSeq = garnet_seq_raw(gout.seqno);
            {
                ScopedLock vl(gVmidLock);
                if (!s->ws && gVmidPool.ownerOf(vmid) == reinterpret_cast<uintptr_t>(s)) {
                    gVmidPool.noteSubmit(vmid, rdna4vmid::kDomainSdma0 + gout.slot_index, rawSeq);
                }
                if (!s->ws) gVmidPool.endSubmit(vmid);
            }
            s->sdmaSlotSeq[gout.slot_index] = rawSeq;
            if (rawSeq > s->lastSdmaSeq) {
                s->lastSdmaSeq = rawSeq;
                s->lastSdmaSubmitNs = n1c_now_ns();
            }
            n1c_session_seqno_publish_locked(s);
            trace_ring_emit(RDNA4N_TRACE_EV_SDMA_SUBMIT, 0u, s->id,
                            trace_ring::trace_pid_of(s->ownerPid), rawSeq, vmid, 0ull);
            emittedSeq = gout.seqno;
        } else {
            if (!s->ws) {
                ScopedLock vl(gVmidLock);
                gVmidPool.endSubmit(vmid);
            }
        }
        src = sdr;
    } else if (batchIp == RDNA4N_HW_IP_COMPUTE) {
        src = kcq_submit_timeline(s, vmid, ibVa, ibBytes, job.num_ibs,
                                  hasFence, fenceAddr,
                                  job.gpu_waits, job.num_gpu_waits,
                                  job.gpu_signals, job.num_gpu_sigs,
                                  &emittedSeq);
        vmid_end_submit(s, vmid);
    } else {
        src = ring_submit_timeline(s, vmid, ibVa, ibBytes, job.num_ibs,
                                   hasFence, fenceAddr,
                                   job.gpu_waits, job.num_gpu_waits,
                                   job.gpu_signals, job.num_gpu_sigs,
                                   &emittedSeq);
        vmid_end_submit(s, vmid);
    }

    if (src == kIOReturnSuccess) {
        *outSeqno = emittedSeq;
    }
    IOLockUnlock(s->lock);
    return src;
}

// ---- Unified n1c_wait (GFX / Compute KCQ / VCN 5.0) ------------------------
// Wire contract (RDNA4N_SEL_WAITSEQ):
//   out[0] = still_busy (0 = completed, 1 = still in flight after slice timeout)
//   out[1] = retired seqno (ring-tagged)
//   out[2] = emitted seqno (ring-tagged)
// Non-hang slice timeouts return kIOReturnSuccess with out[0] = 1 so callers
// can loop; kIOReturnTimeout / kIOReturnAborted are reserved for genuine hangs
// or poisoned sessions.
IOReturn n1c_wait(const N1cRef &ref, uint64_t targetSeq, uint64_t timeoutNs, uint64_t out[3]) {
    if (!out || !seq_tags_valid(targetSeq)) return kIOReturnBadArgument;
    out[0] = out[1] = out[2] = 0ull;

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (__atomic_load_n(&s->poisoned, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&s->faulted, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(s->lock);
        return kIOReturnAborted;
    }
    const bool *faultFlag = &s->faulted;

    if (seq_is_vcn(targetSeq)) {
        if (!gCtx) { IOLockUnlock(s->lock); return kIOReturnNotReady; }
        const uint64_t raw = seq_raw(targetSeq);
        const uint64_t emittedVcn = __atomic_load_n(&s->emittedVcn, __ATOMIC_ACQUIRE);
        if (raw > emittedVcn) { IOLockUnlock(s->lock); return kIOReturnBadArgument; }
        IOLockUnlock(s->lock);
        struct VcnWaitCtx { N1cRef ref; Session *s; };
        VcnWaitCtx wctx { ref, s };
        auto alive = [](void *p) -> bool {
            const auto *c = static_cast<const VcnWaitCtx *>(p);
            if (c->ref.slot >= kMaxSessions || c->ref.id == 0u) return false;
            Session *cur = __atomic_load_n(&gSlot[c->ref.slot], __ATOMIC_ACQUIRE);
            return cur == c->s && cur->open && __atomic_load_n(&cur->id, __ATOMIC_ACQUIRE) == c->ref.id;
        };
        uint64_t vout[3] {};
        const IOReturn vrc = vcn5::wait_user(*gCtx, raw, s->vcnFaultSeq, wait_timeout_ns(timeoutNs), vout, alive, &wctx);
        if (vrc == kIOReturnSuccess) {
            n1c_hdp_invalidate_ring(kHdpRingVcn, seq_raw(vout[1]));
        }
        out[0] = vout[0];
        out[1] = vout[1];
        out[2] = vout[2];
        return vrc;
    }

    if (seq_is_jpeg(targetSeq)) {
        if (!gCtx) { IOLockUnlock(s->lock); return kIOReturnNotReady; }
        const uint64_t raw = seq_raw(targetSeq);
        const uint64_t emittedJpeg = __atomic_load_n(&s->emittedJpeg, __ATOMIC_ACQUIRE);
        if (raw > emittedJpeg) { IOLockUnlock(s->lock); return kIOReturnBadArgument; }
        IOLockUnlock(s->lock);
        struct JpegWaitCtx { N1cRef ref; Session *s; };
        JpegWaitCtx wctx { ref, s };
        auto alive = [](void *p) -> bool {
            const auto *c = static_cast<const JpegWaitCtx *>(p);
            if (c->ref.slot >= kMaxSessions || c->ref.id == 0u) return false;
            Session *cur = __atomic_load_n(&gSlot[c->ref.slot], __ATOMIC_ACQUIRE);
            return cur == c->s && cur->open && __atomic_load_n(&cur->id, __ATOMIC_ACQUIRE) == c->ref.id;
        };
        uint64_t jout[3] {};
        const IOReturn jrc = vcn5::wait_jpeg(*gCtx, raw, s->jpegFaultSeq, wait_timeout_ns(timeoutNs), jout, alive, &wctx);
        if (jrc == kIOReturnSuccess) {
            n1c_hdp_invalidate_ring(kHdpRingVcn, seq_raw(jout[1]));
        }
        out[0] = jout[0];
        out[1] = jout[1];
        out[2] = jout[2];
        return jrc;
    }

    if (seq_is_compute(targetSeq)) {
        const uint64_t emitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
        const uint64_t raw = seq_raw(targetSeq);
        if (raw > emitted) { IOLockUnlock(s->lock); return kIOReturnBadArgument; }
        IOLockUnlock(s->lock);

        uint64_t retired = 0ull;
        const IOReturn rc = kcq_wait(raw, timeoutNs, &retired, faultFlag);
        if (rc == kIOReturnSuccess) {
            const uint64_t curEmitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
            out[0] = 0ull;
            out[1] = seq_with_ring(retired, true);
            out[2] = seq_with_ring(curEmitted, true);
            return kIOReturnSuccess;
        }
        if (rc == kIOReturnTimeout) {
            const IOReturn hrc = hang_poll();
            if (hrc != kIOReturnSuccess) return hrc;
            Session *checkS = session_acquire(ref);
            if (!checkS) return kIOReturnNotReady;
            const bool poisoned = checkS->poisoned || checkS->faulted;
            IOLockUnlock(checkS->lock);
            if (poisoned || n1c_hung()) return kIOReturnAborted;

            const uint64_t curEmitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
            const uint64_t curRetired = kcq_seq_read();
            n1c_hdp_invalidate_ring(kHdpRingKcq, curRetired);
            out[0] = (raw == 0ull || curRetired >= raw) ? 0ull : 1ull;
            out[1] = seq_with_ring(curRetired, true);
            out[2] = seq_with_ring(curEmitted, true);
            return kIOReturnSuccess;
        }
        return rc;
    }

    const bool isWs = s->ws;
    const uint64_t emitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    uint64_t resolved = 0ull;
    if (targetSeq == RDNA4N_SEQ_LAST) {
        resolved = (s->lastGfxSeq <= emitted) ? s->lastGfxSeq : emitted;
    } else {
        const uint32_t wchk = wait_resolve(targetSeq, emitted, &resolved);
        if (wchk != kOk) {
            IOLockUnlock(s->lock);
            return static_cast<IOReturn>(wchk);
        }
    }
    IOLockUnlock(s->lock);

    uint64_t retired = 0ull;
    const IOReturn rc = wait_gfx_seq(resolved, timeoutNs, &retired, faultFlag);
    if (rc == kIOReturnSuccess) {
        bool abortedByTrap = false;
        // Decision 8: WindowServer (isWs) is strictly exempt from aborted-fence timeout reporting.
        if (!isWs && resolved != 0ull && __atomic_load_n(&gSqTrapAbortsTotal, __ATOMIC_ACQUIRE) != 0ull) {
            if (Session *checkS = session_acquire(ref)) {
                abortedByTrap = garnet_sq_trap::sq_trap_consume_aborted_fence(
                    &checkS->sqTrapAbortedSeq, resolved, checkS->ws);
                IOLockUnlock(checkS->lock);
            }
        }
        const uint64_t curEmitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        out[0] = abortedByTrap ? 1ull : 0ull;
        out[1] = retired;
        out[2] = curEmitted;
        return kIOReturnSuccess;
    }
    if (rc == kIOReturnTimeout) {
        const IOReturn hrc = hang_poll();
        if (hrc != kIOReturnSuccess) return hrc;
        Session *checkS = session_acquire(ref);
        if (!checkS) return kIOReturnNotReady;
        const bool poisoned = checkS->poisoned || checkS->faulted;
        const bool abortedByTrap = (!checkS->ws && resolved != 0ull) &&
            garnet_sq_trap::sq_trap_consume_aborted_fence(
                &checkS->sqTrapAbortedSeq, resolved, checkS->ws);
        IOLockUnlock(checkS->lock);
        if (poisoned || n1c_hung()) return kIOReturnAborted;

        const uint64_t curEmitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        const uint64_t curRetired = gfx_seq_read();
        n1c_hdp_invalidate_ring(kHdpRingGfx, curRetired);
        out[0] = (abortedByTrap || (resolved != 0ull && curRetired < resolved)) ? 1ull : 0ull;
        out[1] = curRetired;
        out[2] = curEmitted;
        return kIOReturnSuccess;
    }
    return rc;
}

} // namespace amdgpu
