// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_ring_compute.cpp: MEC async compute KCQ ring emission, fence waiting,
// isolated KCQ hang recovery (MES RESET -> REMOVE_QUEUE -> MQD rebuild -> ADD_QUEUE),
// and compute telemetry counters.

#include "garnet_submit_internal.hpp"
#include "garnet_trace_ring.hpp"
#include "garnet_trace_ring_pure.h"

namespace amdgpu {

namespace {

// Guarded strictly by gKcqRingLock; tracks last successfully queued KCQ submit
// to allow on-chip CS_PARTIAL_FLUSH for consecutive same-session/same-VMID submits
// with zero external timeline waits and zero prior timeline signals.
uint32_t gKcqLastSessionId = 0u;
uint32_t gKcqLastVmid      = 0u;
uint32_t gKcqLastNSigs     = 0u;

uint32_t kcq_ring_write_locked(ComputeQueue &cq, const uint32_t *src, uint32_t dwords) {
    uint32_t *ring = static_cast<uint32_t *>(cq.ring_cpu);
    const uint32_t mask = cq.ring_ptr_mask;
    for (uint32_t i = 0u; i < dwords; ++i) {
        ring[static_cast<uint32_t>(cq.wptr) & mask] = src[i];
        ++cq.wptr;
    }
    return dwords;
}

} // namespace

void kcq_s3_reset_state_locked() {
    gKcqLastSessionId = 0u;
    gKcqLastVmid      = 0u;
    gKcqLastNSigs     = 0u;
    __atomic_store_n(&gKcqLastWsSeq, 0ull, __ATOMIC_RELEASE);
}

uint64_t n1c_compute_hang_ns() {
    static uint64_t cached = 0ull;
    uint64_t v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (v == 0ull) {
        uint32_t arg = 0u;
        const bool present = PE_parse_boot_argn("garnet-compute-hang-ms", &arg, sizeof(arg));
        v = compute_hang_ns(present, arg);
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v;
}

uint64_t kcq_hang_threshold_ns(uint64_t retired) {
    const uint64_t wsSeq = __atomic_load_n(&gKcqLastWsSeq, __ATOMIC_ACQUIRE);
    const bool wsPending = (wsSeq != 0ull && retired < wsSeq);
    const uint64_t ownNs = ring_hang_threshold_ns(/*isCompute=*/true, wsPending, n1c_compute_hang_ns());
    if (retired >= __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE)) return ownNs;
    return shared_hang_threshold_ns(ownNs, gMesUmq.anyComputeQueuePending(), n1c_compute_hang_ns());
}

uint64_t gfx_hang_threshold_ns(uint64_t retired) {
    if (retired >= __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE)) return kHangNs;
    const bool computePending =
        __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE) > kcq_seq_read() || gMesUmq.anyComputeQueuePending();
    return shared_hang_threshold_ns(kHangNs, computePending, n1c_compute_hang_ns());
}

// Caller holds ScopedGfxOffGuard OUTSIDE gKcqRingLock.
IOReturn kcq_ring_put_locked(const uint32_t *dw, uint32_t n) {
    if (!gCtx || !gCtx->dev || !gCtx->kcq.inited || !gCtx->kcq.mapped || !gCtx->kcq.ring_cpu ||
        !dw || n == 0u || n > 512u) {
        return kIOReturnNotReady;
    }
    auto &cq = gCtx->kcq;
    auto &dev = *gCtx->dev;
    if (!dev.gfxoffAwakeForMmio()) return kIOReturnNotReady;
    const uint64_t dbOff = static_cast<uint64_t>(cq.doorbell_index) * kCPDoorbellStride;
    if (dev.bar2 == nullptr || dbOff > dev.bar2Size || 8ull > dev.bar2Size - dbOff) {
        return (dev.bar2 == nullptr) ? kIOReturnNotReady : kIOReturnBadArgument;
    }

    const bool irqOn = n1c_irq_wait_enabled(gCtx);
    const uint64_t t0 = n1c_now_ns();
    uint64_t nextLinkProbeNs = garnet_pcie::kSlowWaitProbeUs * 1000ull;
    for (;;) {
        const uint64_t ep = n1c_irq_epoch();
        sysmem_rmb();
        const uint32_t rptr = cq.rptr_cpu ? (*cq.rptr_cpu & cq.ring_ptr_mask) : 0u;
        const uint32_t freeDw = ring_free64(rptr, cq.wptr, cq.ring_ptr_mask);
        const uint64_t emCheck = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
        if (ring_has_space(freeDw, n) || kcq_seq_read() >= emCheck) break;
        if (pcie_link_lost(dev)) return kIOReturnNotAttached;
        if (dev.graphicsPowerQuarantined()) return kIOReturnNotReady;
        const uint64_t el = n1c_now_ns() - t0;
        if (el >= nextLinkProbeNs) {
            if (pcie_poll_link_lost(dev)) return kIOReturnNotAttached;
            nextLinkProbeNs += garnet_pcie::kSlowWaitProbeUs * 1000ull;
        }
        if (el >= kWaitCapNs) return kIOReturnBusy;
        n1c_irq_relax(irqOn, el, kWaitCapNs - el, ep);
    }

    // Write all packet dwords first (with EOP IRQ bit set in-place) before publishing WPTR.
    if (irqOn && rdna4native::irqwait::has_trailing_release_mem(dw, n)) {
        if (n > 8u) (void)kcq_ring_write_locked(cq, dw, n - 8u);
        uint32_t tail[8];
        memcpy(tail, dw + (n - 8u), sizeof(tail));
        tail[2] = rdna4native::irqwait::dw2_with_eop_int(tail[2]);
        (void)kcq_ring_write_locked(cq, tail, 8u);
    } else {
        (void)kcq_ring_write_locked(cq, dw, n);
    }

    // Pad WPTR to 8-dword fetch alignment for GFX12 MEC before publishing WB and ringing doorbell.
    uint32_t *ring = static_cast<uint32_t *>(cq.ring_cpu);
    while ((cq.wptr & 7ull) != 0ull) {
        ring[static_cast<uint32_t>(cq.wptr) & cq.ring_ptr_mask] = cp_p3_nop1();
        ++cq.wptr;
    }
    sysmem_wmb();
    if (cq.wb_cpu) {
        *reinterpret_cast<volatile uint64_t *>(
            static_cast<uint8_t *>(cq.wb_cpu) + kCPWBOffsetWptr) = cq.wptr;
        sysmem_wmb();
    }
    amdgpu_hdp_flush(dev);
    WDOORBELL64(dev, dbOff, cq.wptr);
    (void)RDOORBELL32(dev, dbOff);
    return kIOReturnSuccess;
}

IOReturn kcq_submit_timeline(Session *s, uint32_t vmid, const uint64_t *ibVa, const uint32_t *ibBytes,
                             uint32_t nIbs, bool hasFence, uint64_t fenceAddr,
                             const timeline::GpuTimelineOp *waits, uint32_t nWaits,
                             const timeline::GpuTimelineOp *sigs, uint32_t nSigs,
                             uint64_t *outTaggedSeq) {
    if (!s || !outTaggedSeq || !gCtx || !gCtx->dev || !gCtx->kcq.mapped) return kIOReturnNotReady;
    if (nIbs == 0u || nIbs > RDNA4N_MAX_IBS || !vmid_ok(vmid)) return kIOReturnBadArgument;
    if (nWaits > RDNA4N_TIMELINE_MAX_DEPS || nSigs > RDNA4N_TIMELINE_MAX_DEPS) return kIOReturnBadArgument;
    if ((nWaits > 0u && !waits) || (nSigs > 0u && !sigs)) return kIOReturnBadArgument;

    constexpr uint32_t kKcqPktCap = 448u;
    static uint32_t gKcqPktScratch[kKcqPktCap];
    const uint64_t seqAddr = gCtx->kcq.wb_bus + kWbOffsetComputeSeq;
    if ((seqAddr & 7ull) != 0ull) return kIOReturnBadArgument;
    if (hasFence && (fenceAddr & 7ull) != 0ull) return kIOReturnBadArgument;

    const uint64_t enterNs = trace_ring_enabled() ? n1c_now_ns() : 0ull;
    uint64_t nextRaw = 0ull;
    uint64_t taggedSeq = 0ull;
    uint64_t acceptNs = 0ull;
    // Independent sibling lock gKcqRingLock: executes in parallel with GFX gRingLock!
    // Acquire ScopedGfxOffGuard BEFORE gKcqRingLock so DisallowGfxOff never runs under ring lock.
    {
        ScopedGfxOffGuard gfxGuard(*gCtx->dev);
        if (!gfxGuard.ok()) return gfxGuard.status();
        ScopedLock rl(gKcqRingLock);
        uint32_t *const pkt = gKcqPktScratch;
        if (__atomic_load_n(&s->faulted, __ATOMIC_ACQUIRE) || __atomic_load_n(&s->poisoned, __ATOMIC_ACQUIRE)) {
            return kIOReturnAborted;
        }
        const uint64_t retired = kcq_seq_read();
        const uint64_t prevEmitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_RELAXED);
        nextRaw = prevEmitted + 1ull;
        taggedSeq = seq_with_ring(nextRaw, true);

        uint32_t k = 0u;
        // MEC MQD sets UNORD_DISPATCH=1 (required on GFX12 to avoid mixed GFX/compute lockups):
        // drain prior compute waves before GFX12 ACQUIRE_MEM via on-chip CS_PARTIAL_FLUSH for
        // back-to-back same-session/same-VMID submits without external waits or prior timeline
        // signals; keep full WAIT_REG_MEM64(seqAddr, prevEmitted) on all other boundaries.
        if (prevEmitted > retired) {
            const uint32_t pn = garnet_kcq_emit_pipeline_sync(
                pkt + k, kKcqPktCap - k, seqAddr, prevEmitted, retired,
                gKcqLastSessionId, s->id, gKcqLastVmid, vmid, nWaits, gKcqLastNSigs);
            if (pn == 0u) return kIOReturnBadArgument;
            k += pn;
        }
        for (uint32_t i = 0u; i < nWaits; ++i) {
            if (k + GARNET_PM4_WAIT_REG_MEM64_DW > kKcqPktCap) return kIOReturnBadArgument;
            const uint32_t wn = garnet_pm4_wait_reg_mem64(pkt + k, waits[i].wb_gpu_addr, waits[i].value);
            if (wn == 0u) return kIOReturnBadArgument;
            k += wn;
        }
        // Unconditionally invalidate GFX12 GL2/GLV/GLK/GLI before IB execution so MEC sees
        // prior GFX/host/CPU-synced writes even when timeline waits were already satisfied (nWaits==0).
        {
            const uint32_t an = garnet_pm4_acquire_mem_sync(pkt + k, kKcqPktCap - k, true);
            if (an == 0u) return kIOReturnBadArgument;
            k += an;
        }

        for (uint32_t i = 0u; i < nIbs; ++i) {
            if (k + 4u > kKcqPktCap) return kIOReturnBadArgument;
            pkt[k++] = cp_p3(kP3_INDIRECT_BUFFER, 2u);
            pkt[k++] = static_cast<uint32_t>(ibVa[i] & 0xFFFFFFFFull);
            pkt[k++] = static_cast<uint32_t>(ibVa[i] >> 32);
            pkt[k++] = kP3_INDIRECT_BUFFER_VALID | (ibBytes[i] >> 2) | (vmid << 24);
        }

        if (hasFence) {
            if (k + GARNET_PM4_RELEASE_MEM64_DW > kKcqPktCap) return kIOReturnBadArgument;
            k += garnet_pm4_release_mem64(pkt + k, fenceAddr, taggedSeq, false);
        }

        for (uint32_t i = 0u; i < nSigs; ++i) {
            if (k + GARNET_PM4_RELEASE_MEM64_DW > kKcqPktCap) return kIOReturnBadArgument;
            const uint32_t sn = garnet_pm4_release_mem64(pkt + k, sigs[i].wb_gpu_addr, sigs[i].value, false);
            if (sn == 0u) return kIOReturnBadArgument;
            k += sn;
        }

        if (k + GARNET_PM4_RELEASE_MEM64_DW > kKcqPktCap) return kIOReturnBadArgument;
        k += garnet_pm4_release_mem64(pkt + k, seqAddr, nextRaw, false);

        const IOReturn prc = kcq_ring_put_locked(pkt, k);
        if (prc != kIOReturnSuccess) return prc;

        gKcqLastSessionId = s->id;
        gKcqLastVmid      = vmid;
        gKcqLastNSigs     = nSigs;
        // Kick gKcqHang and record owner BEFORE publishing gKcqEmitted so a concurrent
        // hang_poll() on cold start or post-idle never sees nextRaw with stale tProgress.
        const uint64_t kickNs = n1c_now_ns();
        if (enterNs != 0ull && kickNs >= enterNs) acceptNs = kickNs - enterNs;
        rdna4native::g2::owner_note(gKcqOwners, nextRaw, static_cast<uint16_t>(s->slot), s->id,
                                    0ull, static_cast<uint8_t>(vmid), kickNs);
        ring_note_submit_stamp(taggedSeq, s->slot, kickNs);
        if (s->ws) {
            __atomic_store_n(&gKcqLastWsSeq, nextRaw, __ATOMIC_RELEASE);
        }
        {
            ScopedLock hl(gHangLock);
            hang_kick(gKcqHang, retired, nextRaw - 1ull, kickNs);
        }
        __atomic_store_n(&gKcqEmitted, nextRaw, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gKcqSubmitCount, 1ull, __ATOMIC_RELAXED);
    }

    // Acquire gVmidLock ONLY after releasing gKcqRingLock (canonical order: gVmidLock -> gKcqRingLock).
    if (!s->ws) {
        ScopedLock vl(gVmidLock);
        if (gVmidPool.ownerOf(vmid) == reinterpret_cast<uintptr_t>(s)) {
            gVmidPool.noteSubmit(vmid, rdna4vmid::kDomainCompute, nextRaw);
        }
    }

    smu_idle_dpm_note_activity(/*canBlock=*/false, /*heavy=*/true);

    uint64_t nowAbs = 0ull;
    clock_get_uptime(&nowAbs);
    n1c_note_session_submit(s->slot, s->id, nowAbs);
    s->lastKcqSeq = nextRaw;
    n1c_session_seqno_publish_locked(s);
    trace_ring_emit(RDNA4N_TRACE_EV_KCQ_SUBMIT, 0u, s->id,
                    trace_ring::trace_pid_of(s->ownerPid), nextRaw,
                    (static_cast<uint64_t>(nIbs) << 32u) | static_cast<uint64_t>(vmid),
                    acceptNs,
                    s->ws ? trace_ring::kTraceFlagSubmitWs : 0u);
    *outTaggedSeq = taggedSeq;
    return kIOReturnSuccess;
}

IOReturn kcq_submit(Session *s, uint32_t vmid, const uint64_t *ibVa, const uint32_t *ibBytes,
                    uint32_t nIbs, bool hasFence, uint64_t fenceAddr, uint64_t *outTaggedSeq) {
    return kcq_submit_timeline(s, vmid, ibVa, ibBytes, nIbs, hasFence, fenceAddr,
                               nullptr, 0u, nullptr, 0u, outTaggedSeq);
}

IOReturn kcq_wait(uint64_t rawTarget, uint64_t timeoutNs, uint64_t *outRetired,
                  const bool *abortFlag) {
    __atomic_fetch_add(&gKcqWaitCount, 1ull, __ATOMIC_RELAXED);
    const uint64_t startNs = n1c_now_ns();
    const uint64_t capNs = wait_timeout_ns(timeoutNs);
    const bool irqOn = n1c_irq_wait_enabled(gCtx);
    uint64_t nextLinkProbeNs = garnet_pcie::kSlowWaitProbeUs * 1000ull;

    for (;;) {
        const uint64_t epoch = n1c_irq_epoch();
        const uint64_t retired = kcq_seq_read();
        if (outRetired) *outRetired = retired;
        const uint64_t nowNs = n1c_now_ns();
        account_retired_kcq(retired, nowNs);

        if (retired >= rawTarget) {
            n1c_hdp_invalidate_ring(kHdpRingKcq, retired);
            ScopedLock hl(gHangLock);
            hang_note(gKcqHang, retired, __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE), nowNs);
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
            if (capNs > 0ull) {
                __atomic_fetch_add(&gKcqTimeoutCount, 1ull, __ATOMIC_RELAXED);
            }
            if (capNs >= 1000000ull) {
                trace_ring_emit(RDNA4N_TRACE_EV_KCQ_RETIRE, 0u, 0u, 0u, rawTarget, elapsed, 0ull,
                                trace_ring::kTraceFlagRetireTimeout);
            }
            if (capNs >= kWaitCapNs) {
                const uint64_t hangThreshNs = kcq_hang_threshold_ns(retired);
                bool stalled = false;
                {
                    ScopedLock hl(gHangLock);
                    stalled = wait_cap_stalled(gKcqHang, retired, __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE),
                                               nowNs, hangThreshNs);
                }
                if (stalled && evict_hung_user_queue("kcq-wait-timeout", 1000u)) return kIOReturnTimeout;
                if (stalled) return hang_from_wait(1u, kMaxSessions, 0u, "kcq-wait-timeout");
            }
            return kIOReturnTimeout;
        }
        n1c_irq_relax(irqOn, elapsed, capNs - elapsed, epoch);
    }
}

IOReturn kcq_recover(const char *why, uint32_t suspectSlot, uint32_t suspectId) {
    if (!gCtx || !gCtx->dev || !gCtx->kcq.inited) {
        hang_announce(why ? why : "kcq-no-ctx");
        return kIOReturnAborted;
    }

    const bool isDiag = (why != nullptr && strcmp(why, "g1-diag-kcq") == 0);

    uint64_t emitted = 0ull;
    uint32_t guiltySlot = suspectSlot;
    uint32_t guiltyId   = suspectId;
    bool guiltyKnown = false;
    uint64_t priorAttempts = 0ull;
    {
        ScopedLock rl(gKcqRingLock);
        emitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
        const uint64_t retired = kcq_seq_read();
        if (!isDiag && retired >= emitted) {
            ScopedLock hl(gHangLock);
            gKcqHang.hung        = false;
            gKcqHang.lastRetired = retired;
            gKcqHang.tProgress   = n1c_now_ns();
            return kIOReturnSuccess;
        }
        priorAttempts = recovery_budget_used_now();
        if (guiltySlot < kMaxSessions && guiltyId != 0u) {
            guiltyKnown = true;
        } else {
            const rdna4native::g2::Guilty g = rdna4native::g2::guilty_of(gKcqOwners, retired, emitted);
            if (g.known && g.slot != rdna4native::g2::kOwnerKernel && g.slot < kMaxSessions) {
                guiltyKnown = true;
                guiltySlot  = g.slot;
                guiltyId    = g.sessId;
            }
        }
    }

    Session *gs = (guiltyKnown && guiltySlot < kMaxSessions && guiltyId != 0u)
                      ? __atomic_load_n(&gSlot[guiltySlot], __ATOMIC_ACQUIRE)
                      : nullptr;
    const bool isUser = (gs != nullptr && gs->open &&
                         __atomic_load_n(&gs->id, __ATOMIC_ACQUIRE) == guiltyId);
    const bool isWs = isUser && gs->ws;
    const uint32_t guiltyPid = (isUser && gs->ownerPid > 0)
                                   ? static_cast<uint32_t>(gs->ownerPid)
                                   : 0u;

    hang_log_gpu_state(why);
    if (!isDiag) {
        const uint32_t act = rdna4native::g2::kcq_stall_action_budgeted(
            gCtx->kcq.mapped, guiltyKnown, guiltySlot, isUser,
            mes_timeout_seen(), /*g1Holds=*/false, priorAttempts);
        if (act != rdna4native::g2::kStallRecover) {
            AMDGPU_LOG("native", "kcq_recover: latching HUNG (why=%s slot=%u id=%u ws=%u attempts=%llu)",
                       why ? why : "?", guiltySlot, guiltyId, isWs ? 1u : 0u,
                       static_cast<unsigned long long>(priorAttempts));
            hang_announce(why ? why : "kcq-stall-latch");
            return kIOReturnAborted;
        }
    }

    if (isUser && gs->isApp && gs->appKey != 0ull) {
        n1c_video_strike(gs->appKey);
    }

    const char *failTag = nullptr;
    uint64_t lostFrom = 0ull;
    uint32_t sessionsHit = 0u;
    {
        ScopedGfxOffGuard gfxGuard(*gCtx->dev);
        if (!gfxGuard.ok()) {
            ++gKcqResetStat.attempts;
            recovery_budget_charge_now();
            __atomic_fetch_add(&gKcqRecoverFailCount, 1ull, __ATOMIC_RELAXED);
            AMDGPU_LOG("native", "kcq_recover: GFXOFF guard failed (%#x)", gfxGuard.status());
            hang_announce("kcq-gfxoff-failed");
            return kIOReturnAborted;
        }

        // Poison guilty session and park its VMID under gVmidLock BEFORE taking gKcqRingLock.
        // WindowServer only loses the jobs in the ring; refusing its later work would end the desktop.
        if (isUser && !isWs) {
            __atomic_store_n(&gs->poisoned, true, __ATOMIC_RELEASE);
            __atomic_store_n(&gs->guilty, true, __ATOMIC_RELEASE);
            ScopedLock vl(gVmidLock);
            const uint32_t bv = __atomic_load_n(&gs->boundVmid, __ATOMIC_ACQUIRE);
            const bool stillOwns = (bv != 0u) &&
                gVmidPool.ownerOf(bv) == reinterpret_cast<uintptr_t>(gs);
            if (stillOwns && gParkRootPa != 0ull) {
                (void)program_root_locked(bv, gParkRootPa);
            }
        }

        ScopedLock rl(gKcqRingLock);
        // The poller and fence waiter can both observe the same stall. Keep
        // submissions made after the first successful reset on the new queue.
        if (n1c_hung()) return kIOReturnAborted;
        if (!isDiag && kcq_seq_read() >= emitted) return kIOReturnSuccess;
        gKcqLastSessionId = 0u;
        gKcqLastVmid      = 0u;
        gKcqLastNSigs     = 0u;
        ++gKcqResetStat.attempts;
        recovery_budget_charge_now();
        emitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);

        auto &dev = *gCtx->dev;
        auto &cq  = gCtx->kcq;
        auto &mes = gCtx->mes;

        // 1. MES RESET + REMOVE_QUEUE (mes_reset_legacy_compute_queue performs both atomically).
        //    Outer gfxGuard already holds GFXOFF disallowed; pass callerHoldsGfxOff=true so
        //    MES/CP helpers never nest SmuSeq inside gKcqRingLock.
        const kern_return_t resetKr = mes_reset_legacy_compute_queue(
            dev, mes, cq.pipe, cq.queue, cq.doorbell_index, /*callerHoldsGfxOff=*/true);
        if (resetKr != kIOReturnSuccess) {
            ++gKcqResetStat.failRemove;
            __atomic_fetch_add(&gKcqRecoverFailCount, 1ull, __ATOMIC_RELAXED);
            failTag = "kcq-reset-failed";
        }

        if (!failTag) {
            // 2. Refill ring with Type-3 NOPs (never 0x00000000 Type-0 register writes) & advance seqno.
            cq.mapped = false;
            gCtx->kcqMapped = false;
            if (cq.ring_cpu) {
                auto *ring = static_cast<volatile uint32_t *>(cq.ring_cpu);
                for (uint32_t i = 0u; i < cq.ring_size_dwords; ++i) {
                    ring[i] = cp_p3_nop1();
                }
                sysmem_wmb();
            }
            cq.wptr = 0ull;
            if (cq.rptr_cpu) *cq.rptr_cpu = 0u;
            if (cq.wb_cpu) {
                *reinterpret_cast<volatile uint64_t *>(
                    static_cast<uint8_t *>(cq.wb_cpu) + kCPWBOffsetWptr) = 0ull;
            }
            lostFrom = kcq_seq_read();
            if (volatile uint64_t *slot = kcq_seq_slot()) {
                *slot = emitted;
                sysmem_wmb();
            }
            __atomic_store_n(&gKcqRetired, emitted, __ATOMIC_RELEASE);

            // 3. Rebuild MQD, publish to VRAM, and re-map via MES ADD_QUEUE.
            const kern_return_t mqdKr = cp_compute_mqd_init(dev, cq);
            const kern_return_t pubKr = (mqdKr == kIOReturnSuccess) ? cp_compute_mqd_publish(dev, cq) : mqdKr;
            const kern_return_t mapKr = (pubKr == kIOReturnSuccess)
                ? cp_compute_queue_map_mes(dev, cq, mes, /*callerHoldsGfxOff=*/true)
                : pubKr;
            if (mapKr != kIOReturnSuccess) {
                ++gKcqResetStat.failMap;
                __atomic_fetch_add(&gKcqRecoverFailCount, 1ull, __ATOMIC_RELAXED);
                failTag = "kcq-remap-failed";
            } else {
                gCtx->kcqMapped = true;
            }
        }

        if (!failTag) {
            // 4. Verify restored queue with a quick fence probe.
            const kern_return_t probeKr = cp_compute_queue_test(dev, cq, 500000ull);
            if (probeKr != kIOReturnSuccess) {
                ++gKcqResetStat.failProbe;
                __atomic_fetch_add(&gKcqRecoverFailCount, 1ull, __ATOMIC_RELAXED);
                failTag = "kcq-probe-failed";
            }
        }

        if (!failTag) {
            const uint64_t recNowNs = n1c_now_ns();
            {
                ScopedLock hl(gHangLock);
                gKcqHang.hung        = false;
                gKcqHang.lastRetired = emitted;
                gKcqHang.tProgress   = recNowNs;
                sessionsHit = rdna4native::g2::reset_impact_note(gResetImpact, gKcqOwners, lostFrom, emitted);
            }
            ++gKcqResetStat.ok;
            __atomic_fetch_add(&gKcqRecoverCount, 1ull, __ATOMIC_RELAXED);
            garnet_telem::ring_acct_reset(gKcqAcct, emitted, recNowNs);
        }
    }

    // Release gKcqRingLock BEFORE hang_announce / timeline completion / n1c_irq_notify to avoid AB-BA lock inversion.
    if (failTag) {
        hang_announce(failTag);
        return kIOReturnAborted;
    }
    gTimelineMgr.completeOnRingReset(/*ringKind=*/1u, emitted);
    n1c_irq_notify();
    n1c_notify_gpu_restart(kRestartRingKcq, guiltyPid, why ? why : "kcq-reset");
    AMDGPU_LOG("native", "kcq_recover OK why=%s guiltySlot=%u id=%u dropped jobs=%llu sessions=%u",
               why ? why : "?", guiltySlot, guiltyId,
               static_cast<unsigned long long>(emitted > lostFrom ? emitted - lostFrom : 0ull), sessionsHit);
    return kIOReturnSuccess;
}

void n1c_compute_telemetry_counts(uint64_t *kcqSubmits, uint64_t *gfxSubmits,
                                  uint64_t *kcqEmitted, uint64_t *kcqRetired) {
    if (kcqSubmits) *kcqSubmits = __atomic_load_n(&gKcqSubmitCount, __ATOMIC_RELAXED);
    if (gfxSubmits) *gfxSubmits = __atomic_load_n(&gGfxSubmitCount, __ATOMIC_RELAXED);
    if (kcqEmitted) *kcqEmitted = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
    if (kcqRetired) *kcqRetired = kcq_seq_read();
}

void n1c_compute_telemetry_detail(uint64_t *kcqWaits, uint64_t *kcqTimeouts,
                                  uint64_t *kcqRecoveries, uint64_t *kcqRecoveryFails,
                                  uint64_t *gfxEmitted, uint64_t *gfxRetired) {
    if (kcqWaits)         *kcqWaits         = __atomic_load_n(&gKcqWaitCount, __ATOMIC_RELAXED);
    if (kcqTimeouts)      *kcqTimeouts      = __atomic_load_n(&gKcqTimeoutCount, __ATOMIC_RELAXED);
    if (kcqRecoveries)    *kcqRecoveries    = __atomic_load_n(&gKcqRecoverCount, __ATOMIC_RELAXED);
    if (kcqRecoveryFails) *kcqRecoveryFails = __atomic_load_n(&gKcqRecoverFailCount, __ATOMIC_RELAXED);
    if (gfxEmitted)       *gfxEmitted       = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    if (gfxRetired)       *gfxRetired       = gfx_seq_read();
}

} // namespace amdgpu
