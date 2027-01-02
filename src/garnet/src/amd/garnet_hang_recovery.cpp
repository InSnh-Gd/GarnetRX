// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_hang_recovery.cpp: G1/G2 hang detection, guilty-session blame via
// ring owner log, bounded MES queue reset & park-root recovery, session
// poisoning, and sticky HUNG quarantine latch.

#include "garnet_submit_internal.hpp"
#include "garnet_fan_control.hpp"
#include "../GarnetPrimaryFramebuffer.hpp"
#include "amdgpu_ih.h"
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>

namespace amdgpu {

rdna4utcl2::VmidQuarantineTable gUtcl2Quarantine {};

namespace {

volatile uint32_t gHungLatch { 0u };

// Asynchronous UTCL2 recovery worker so blocking DisallowGfxOff SMU RPC,
// GC MMIO fault reads/clears, VMID root parking, MES RESET_QUEUE / REMOVE_QUEUE,
// 500 ms ring probes, and primary-FB HUNG fallback never run on irqWorkLoop or gRingLock.
constexpr uint32_t kUtcl2RecBitGfx    = 1u << 0;
constexpr uint32_t kUtcl2RecBitKcq    = 1u << 1;
constexpr uint32_t kUtcl2RecBitUmq    = 1u << 2;
constexpr uint32_t kUtcl2RecBitHungFb = 1u << 3;
constexpr uint32_t kUtcl2RecBitFault  = 1u << 4;

constexpr uint32_t kUtcl2FaultQueueCap = 32u;

thread_call_t     gUtcl2RecoverCall     { nullptr };
volatile uint32_t gUtcl2RecoverStopping { 0u };
volatile uint32_t gUtcl2RecoverInFlight { 0u };
volatile uint32_t gUtcl2RecoverMask     { 0u };
volatile uint32_t gUtcl2RecoverSlot     { kMaxSessions };
volatile uint32_t gUtcl2RecoverSessId   { 0u };
volatile uint64_t gUtcl2FaultUmqTokens[kMaxSessions] {};

// Bounded UTCL2 IH fault queue (protected strictly by leaf lock gHangLock).
rdna4utcl2::Utcl2FaultPacket gUtcl2FaultQueue[kUtcl2FaultQueueCap] {};
uint32_t                     gUtcl2FaultHead     { 0u };
uint32_t                     gUtcl2FaultCount    { 0u };
bool                         gUtcl2FaultOverflow { false };

void process_utcl2_fault_async(rdna4utcl2::Utcl2FaultPacket pkt);

bool pop_utcl2_fault(rdna4utcl2::Utcl2FaultPacket *outPkt, bool *outOverflow) {
    if (outOverflow) *outOverflow = false;
    if (!gHangLock) return false;
    ScopedLock hl(gHangLock);
    if (gUtcl2FaultOverflow) {
        gUtcl2FaultOverflow = false;
        if (outOverflow) *outOverflow = true;
    }
    if (gUtcl2FaultCount == 0u) return false;
    *outPkt = gUtcl2FaultQueue[gUtcl2FaultHead];
    gUtcl2FaultHead = (gUtcl2FaultHead + 1u) % kUtcl2FaultQueueCap;
    --gUtcl2FaultCount;
    return true;
}

void utcl2_async_recover_cb(thread_call_param_t, thread_call_param_t) {
    __atomic_fetch_add(&gUtcl2RecoverInFlight, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gUtcl2RecoverStopping, __ATOMIC_SEQ_CST) == 0u) {
        for (;;) {
            const uint32_t mask = __atomic_exchange_n(&gUtcl2RecoverMask, 0u, __ATOMIC_ACQ_REL);
            if (mask == 0u || __atomic_load_n(&gUtcl2RecoverStopping, __ATOMIC_SEQ_CST) != 0u) {
                break;
            }
            if ((mask & kUtcl2RecBitHungFb) != 0u) {
                garnet_primary_fb_notify_accel_unavailable(nullptr);
                garnet_display_nub_notify_accel_unavailable(nullptr);
            }
            if ((mask & kUtcl2RecBitFault) != 0u && !n1c_hung()) {
                for (;;) {
                    if (__atomic_load_n(&gUtcl2RecoverStopping, __ATOMIC_SEQ_CST) != 0u || n1c_hung()) {
                        break;
                    }
                    rdna4utcl2::Utcl2FaultPacket pkt {};
                    bool overflow = false;
                    const bool havePkt = pop_utcl2_fault(&pkt, &overflow);
                    if (overflow) {
                        hang_announce("utcl2-fault-queue-overflow");
                        break;
                    }
                    if (!havePkt) break;
                    process_utcl2_fault_async(pkt);
                }
            }
            if (n1c_hung()) continue;
            const uint32_t slot   = __atomic_load_n(&gUtcl2RecoverSlot, __ATOMIC_ACQUIRE);
            const uint32_t sessId = __atomic_load_n(&gUtcl2RecoverSessId, __ATOMIC_ACQUIRE);
            if ((mask & kUtcl2RecBitUmq) != 0u && gCtx && gCtx->dev) {
                for (uint32_t s = 0u; s < kMaxSessions; ++s) {
                    const uint64_t tok = __atomic_exchange_n(&gUtcl2FaultUmqTokens[s], 0ull, __ATOMIC_ACQ_REL);
                    if (tok == 0ull || n1c_hung()) continue;
                    const bool clean = gMesUmq.releaseSession(
                        *gCtx->dev, gCtx->gmc, gCtx->mes, tok,
                        /*forceLeak=*/false, /*preserveLeakRecord=*/true, /*resetBeforeRemove=*/true);
                    if (clean) {
                        (void)flush_mes_vmids();
                    } else {
                        AMDGPU_LOG("hang", "utcl2: MES UMQ evict failed slot=%u tok=0x%llx (mesTimeout=%u)",
                                   s, static_cast<unsigned long long>(tok), mes_timeout_seen() ? 1u : 0u);
                        hang_announce("utcl2-mes-umq-evict-failed");
                        break;
                    }
                }
            }
            if ((mask & kUtcl2RecBitKcq) != 0u && !n1c_hung()) {
                (void)kcq_recover("utcl2-kcq-stall", slot, sessId);
            }
            if ((mask & kUtcl2RecBitGfx) != 0u && !n1c_hung()) {
                (void)g2_recover("utcl2-gfx-stall", slot, sessId);
            }
        }
    }
    __atomic_fetch_sub(&gUtcl2RecoverInFlight, 1u, __ATOMIC_RELEASE);
}

void schedule_utcl2_async_recovery(uint32_t bit, uint32_t ownerSlot, uint32_t ownerSessId) {
    if (__atomic_load_n(&gUtcl2RecoverStopping, __ATOMIC_SEQ_CST) != 0u) return;
    thread_call_t call = __atomic_load_n(&gUtcl2RecoverCall, __ATOMIC_ACQUIRE);
    if (!call) {
        thread_call_t created = thread_call_allocate(&utcl2_async_recover_cb, nullptr);
        if (created &&
            !OSCompareAndSwapPtr(nullptr, created, reinterpret_cast<void *volatile *>(&gUtcl2RecoverCall))) {
            (void)thread_call_free(created);
        }
        call = __atomic_load_n(&gUtcl2RecoverCall, __ATOMIC_ACQUIRE);
    }
    if (!call) {
        if ((bit & (kUtcl2RecBitHungFb | kUtcl2RecBitFault)) == 0u) {
            hang_announce("utcl2-async-alloc-failed");
        }
        return;
    }
    if ((bit & (kUtcl2RecBitGfx | kUtcl2RecBitKcq)) != 0u) {
        __atomic_store_n(&gUtcl2RecoverSlot, ownerSlot, __ATOMIC_RELEASE);
        __atomic_store_n(&gUtcl2RecoverSessId, ownerSessId, __ATOMIC_RELEASE);
    }
    __atomic_fetch_or(&gUtcl2RecoverMask, bit, __ATOMIC_ACQ_REL);
    (void)thread_call_enter(call);
}

Session *find_session_for_vmid_locked(uint32_t vmid) {
    if (vmid == kNativeVmid) {
        const uint32_t wsSlot = __atomic_load_n(&gWsSlot, __ATOMIC_ACQUIRE);
        if (wsSlot < kMaxSessions) {
            Session *ws = __atomic_load_n(&gSlot[wsSlot], __ATOMIC_ACQUIRE);
            if (ws && __atomic_load_n(&ws->id, __ATOMIC_ACQUIRE) != 0u &&
                __atomic_load_n(&ws->boundVmid, __ATOMIC_ACQUIRE) == kNativeVmid) {
                return ws;
            }
        }
        return nullptr;
    }
    if (!rdna4utcl2::is_user_vmid(vmid)) return nullptr;
    const uintptr_t owner = gVmidPool.ownerOf(vmid);
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        Session *s = __atomic_load_n(&gSlot[i], __ATOMIC_ACQUIRE);
        if (!s || __atomic_load_n(&s->id, __ATOMIC_ACQUIRE) == 0u) continue;
        if (owner != 0u) {
            if (reinterpret_cast<uintptr_t>(s) == owner) return s;
        } else if (__atomic_load_n(&s->boundVmid, __ATOMIC_ACQUIRE) == vmid) {
            return s;
        }
    }
    return nullptr;
}

uint32_t gRecoveryRefillLatch { rdna4latch::kLatchUnset };
rdna4native::g2::RecoveryBudget gRecoveryBudget {}; // guarded by gHangLock
GpuRestartNotifyFn gGpuRestartFn  { nullptr };      // guarded by gHangLock
void              *gGpuRestartCtx { nullptr };      // guarded by gHangLock

uint64_t recovery_refill_ns() {
    uint32_t v = __atomic_load_n(&gRecoveryRefillLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        v = (PE_parse_boot_argn("garnet-recovery-refill", &arg, sizeof(arg)) && arg == 0u) ? 0u : 1u;
        __atomic_store_n(&gRecoveryRefillLatch, v, __ATOMIC_RELEASE);
    }
    return v != 0u ? rdna4native::g2::kRecoveryRefillNs : 0ull;
}

} // namespace

uint64_t recovery_budget_used_now() {
    const uint64_t refillNs = recovery_refill_ns();
    ScopedLock hl(gHangLock);
    return rdna4native::g2::recovery_budget_used(gRecoveryBudget, n1c_now_ns(), refillNs);
}

void recovery_budget_charge_now() {
    const uint64_t refillNs = recovery_refill_ns();
    ScopedLock hl(gHangLock);
    gRecoveryBudget = rdna4native::g2::recovery_budget_charge(gRecoveryBudget, n1c_now_ns(), refillNs);
}

void n1c_set_gpu_restart_callback(GpuRestartNotifyFn fn, void *ctx) {
    ScopedLock hl(gHangLock);
    __atomic_store_n(&gGpuRestartCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gGpuRestartFn, fn, __ATOMIC_RELEASE);
}

void n1c_notify_gpu_restart(uint32_t ringKind, uint32_t guiltyPid, const char *reason) {
    GpuRestartNotifyFn fn = nullptr;
    void *ctx = nullptr;
    {
        ScopedLock hl(gHangLock);
        fn  = __atomic_load_n(&gGpuRestartFn, __ATOMIC_ACQUIRE);
        ctx = __atomic_load_n(&gGpuRestartCtx, __ATOMIC_ACQUIRE);
        // The accelerator can unregister and go away as soon as the lock is dropped.
        if (fn != nullptr && ctx != nullptr) static_cast<OSObject *>(ctx)->retain();
    }
    if (fn != nullptr) {
        fn(ctx, ringKind, guiltyPid, reason ? reason : "gpu-restart");
        if (ctx != nullptr) static_cast<OSObject *>(ctx)->release();
    }
}

bool n1c_hung() {
    return __atomic_load_n(&gHungLatch, __ATOMIC_ACQUIRE) != 0u;
}

bool n1c_g1_latched_on() {
    uint32_t v = __atomic_load_n(&gG1Latch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 0u;
        const bool present = PE_parse_boot_argn("garnet-g1", &arg, sizeof(arg));
        v = rdna4native::g1::latch_value(present, arg);
        __atomic_store_n(&gG1Latch, v, __ATOMIC_RELEASE);
    }
    return rdna4native::g1::latch_is_on(v);
}

void hang_log(const char *tag, uint64_t emitted, uint64_t retired) {
    uint32_t fLo = 0u, fHi = 0u;
    uint64_t fAddr = 0ull;
    fault_snap(&fLo, &fHi, &fAddr);
    uint64_t cpWptr = 0ull;
    uint32_t cpRptr = 0u;
    uint32_t gfxoffHwAllowed = 0u;
    if (gCtx) {
        if (gCtx->cp.inited) {
            cpWptr = gCtx->cp.wptr;
            if (gCtx->cp.rptr_cpu) {
                sysmem_rmb();
                cpRptr = *gCtx->cp.rptr_cpu;
            }
        }
        if (gCtx->dev) {
            gfxoffHwAllowed = __atomic_load_n(&gCtx->dev->gfxoffHwAllowed, __ATOMIC_ACQUIRE) ? 1u : 0u;
        }
    }
    const uint32_t umqActive = gMesUmq.activeCount();
    AMDGPU_LOG("hang", "%s: emitted=%llu retired=%llu cpWptr=0x%llx cpRptr=0x%x gfxoffHwAllowed=%u umqActive=%u faultLo=0x%08x faultHi=0x%08x faultAddr=0x%llx",
               tag ? tag : "hang",
               (unsigned long long)emitted, (unsigned long long)retired,
               (unsigned long long)cpWptr, cpRptr, gfxoffHwAllowed, umqActive,
               fLo, fHi, (unsigned long long)fAddr);
}

// Logs what the GPU is stuck on. Must run before a reset wipes it, with no lock held:
// the GFXOFF guard can block, and registers of a powered-down engine read as garbage.
void hang_log_gpu_state(const char *why) {
    static volatile uint32_t reports = 0u;
    constexpr uint32_t kMaxReports = 4u; // keeps the log of the boot in the ring
    if (!gCtx || !gCtx->dev) return;
    if (__atomic_load_n(&reports, __ATOMIC_RELAXED) >= kMaxReports ||
        __atomic_fetch_add(&reports, 1u, __ATOMIC_RELAXED) >= kMaxReports) return;

    const DeviceContext &dev = *gCtx->dev;
    ScopedGfxOffGuard guard(dev);
    if (!guard.ok()) {
        AMDGPU_LOG("hang", "state (%s): not readable, GFXOFF guard %#x", why ? why : "?", guard.status());
        return;
    }
    auto read = [&dev](uint32_t reg, int baseIdx) {
        return RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, baseIdx, reg));
    };
    constexpr uint32_t kCount = sizeof(GFXRegsRO::kStateRegs) / sizeof(GFXRegsRO::kStateRegs[0]);
    static_assert(kCount % 4u == 0u, "the report prints four registers per line");
    for (uint32_t i = 0u; i < kCount; i += 4u) {
        const GFXRegsRO::StateReg *r = &GFXRegsRO::kStateRegs[i];
        AMDGPU_LOG("hang", "state (%s): %s=0x%08x %s=0x%08x %s=0x%08x %s=0x%08x", why ? why : "?",
                   r[0].name, read(r[0].reg, r[0].baseIdx), r[1].name, read(r[1].reg, r[1].baseIdx),
                   r[2].name, read(r[2].reg, r[2].baseIdx), r[3].name, read(r[3].reg, r[3].baseIdx));
    }
    const uint32_t dumps[] = { GFXRegsRO::CP_ME_HEADER_DUMP, GFXRegsRO::CP_PFP_HEADER_DUMP };
    for (uint32_t d = 0u; d < 2u; ++d) {
        uint32_t h[GFXRegsRO::kHeaderDumpReads];
        for (uint32_t &v : h) v = read(dumps[d], 0);
        AMDGPU_LOG("hang", "state (%s): last %s packets %08x %08x %08x %08x %08x %08x %08x %08x", why ? why : "?",
                   d == 0u ? "ME" : "PFP", h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
    }
}

void hang_announce(const char *why) {
    const uint32_t prev = __atomic_exchange_n(&gHungLatch, 1u, __ATOMIC_ACQ_REL);
    if (prev == 0u) {
        {
            ScopedLock hl(gHangLock);
            (void)hang_latch_wait(gHang);
            (void)hang_latch_wait(gKcqHang);
        }
        hang_log(why ? why : "HUNG-LATCHED",
                 __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE), gfx_seq_read());
        if (gCtx && gCtx->dev) {
            gSdmaUserRings.quarantineOnHang(*gCtx->dev);
        }
        gTimelineMgr.quarantineOnHang();
        gMesUmq.quarantineOnHang();
        garnet_accel_link::hung_latched();
        fan_on_power_event(garnet_fan::PowerEvent::Hung);
        rdna4disp_on_hung_latched();
        n1c_irq_notify();
        schedule_utcl2_async_recovery(kUtcl2RecBitHungFb, kMaxSessions, 0u);
        n1c_notify_gpu_restart(kRestartRingLatch, 0u, why ? why : "HUNG-LATCHED");
    }
}

// A hung user queue holds the engine, so the kernel queues behind it complete nothing and look hung
// themselves. Ends only the program that owns it and gives the kernel queues a new period.
// True when the caller should wait on instead of recovering a kernel queue.
bool evict_hung_user_queue(const char *why, uint32_t sampleMs) {
    static volatile uint32_t running = 0u;
    if (!gCtx || !gCtx->dev || !gMesUmq.isReady() || gMesUmq.activeCount() == 0u) return false;
    if (__atomic_exchange_n(&running, 1u, __ATOMIC_ACQ_REL) != 0u) return true;

    bool evicted = false;
    uint32_t stuckVmid = 0u;
    if (const uint64_t token = gMesUmq.findStuckGfxSession(*gCtx->dev, sampleMs, &stuckVmid)) {
        hang_log_gpu_state(why);
        const uint32_t slot = static_cast<uint32_t>(token >> 32);
        const uint32_t id   = static_cast<uint32_t>(token);
        Session *s = slot < kMaxSessions ? __atomic_load_n(&gSlot[slot], __ATOMIC_ACQUIRE) : nullptr;
        const bool open = s != nullptr && s->open && __atomic_load_n(&s->id, __ATOMIC_ACQUIRE) == id;
        const uint32_t pid = (open && s->ownerPid > 0) ? static_cast<uint32_t>(s->ownerPid) : 0u;
        // Broadcast SQ_CMD (CMD=5 HOST_TRAP) to the stuck MES VMID's waves outside all locks
        // (Rank 0 ScopedGfxOffGuard + rlc_safe_mode + gfx_index_mutex inside mes_trap_vmid_waves)
        // before Decision 16's HQD reset/remove sequence (300 ms kMesStuckQueueUs control-plane timeout).
        if (n1c_sq_trap_on() && rdna4utcl2::is_mes_vmid(stuckVmid)) {
            (void)mes_trap_vmid_waves(*gCtx->dev, stuckVmid, /*pulses=*/4u, /*callerHoldsGfxOff=*/false);
        }
        if (open) {
            __atomic_store_n(&s->poisoned, true, __ATOMIC_RELEASE);
            __atomic_store_n(&s->guilty, true, __ATOMIC_RELEASE);
            if (s->isApp && s->appKey != 0ull) n1c_video_strike(s->appKey);
        }
        evicted = gMesUmq.releaseSession(*gCtx->dev, gCtx->gmc, gCtx->mes, token, /*forceLeak=*/false,
                                         /*preserveLeakRecord=*/true, /*resetBeforeRemove=*/true);
        AMDGPU_LOG("hang", "%s the hung user queue of slot=%u id=%u pid=%u (%s)",
                   evicted ? "evicted" : "could not remove", slot, id, pid, why);
        if (evicted) {
            (void)flush_mes_vmids();
            n1c_notify_gpu_restart(kRestartRingGfx, pid, why);
        } else {
            hang_announce("umq-hang-evict-failed");
        }
    }
    if (evicted) {
        const uint64_t nowNs = n1c_now_ns();
        ScopedLock hl(gHangLock);
        gHang.hung = gKcqHang.hung = false;
        gHang.lastRetired    = gfx_seq_read();
        gKcqHang.lastRetired = kcq_seq_read();
        gHang.tProgress = gKcqHang.tProgress = nowNs;
    }
    __atomic_store_n(&running, 0u, __ATOMIC_RELEASE);
    n1c_irq_notify();
    return evicted && !n1c_hung();
}

IOReturn hang_poll() {
    if (n1c_hung()) return kIOReturnAborted;
    const uint64_t nowNs = n1c_now_ns();
    const uint64_t gfxE = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    const uint64_t gfxR = gfx_seq_read();
    const uint64_t gfxThreshNs = gfx_hang_threshold_ns(gfxR);
    bool gfxTimedOut = false;
    {
        ScopedLock hl(gHangLock);
        gfxTimedOut = hang_detect(gHang, gfxR, gfxE, nowNs, gfxThreshNs);
    }
    if (gfxTimedOut) {
        if (evict_hung_user_queue("gfx-poll-expired", 100u)) return kIOReturnSuccess;
        return hang_from_wait(0u, kMaxSessions, 0u, "gfx-poll-expired");
    }

    const uint64_t kcqE = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
    const uint64_t kcqR = kcq_seq_read();
    const uint64_t kcqThreshNs = kcq_hang_threshold_ns(kcqR);
    bool kcqTimedOut = false;
    {
        ScopedLock hl(gHangLock);
        kcqTimedOut = hang_detect(gKcqHang, kcqR, kcqE, nowNs, kcqThreshNs);
    }
    if (kcqTimedOut) {
        if (evict_hung_user_queue("kcq-poll-expired", 1000u)) return kIOReturnSuccess;
        return hang_from_wait(1u, kMaxSessions, 0u, "kcq-poll-expired");
    }
    return kIOReturnSuccess;
}

IOReturn g2_recover(const char *why, uint32_t suspectSlot, uint32_t suspectId) {
    if (!gCtx || !gCtx->dev || !gCtx->cp.inited) {
        hang_announce(why ? why : "g2-no-ctx");
        return kIOReturnAborted;
    }

    const bool isDiag = (why != nullptr && strcmp(why, "g1-diag-trigger") == 0);

    // 1. Inspect guilty owner and recovery budget under gRingLock, then release gRingLock
    //    BEFORE taking gVmidLock / gSessionTableLock (canonical order: gVmidLock -> gRingLock).
    uint64_t emitted = 0ull;
    uint32_t guiltySlot = suspectSlot;
    uint32_t guiltyId   = suspectId;
    uint32_t resetVmid  = 0u;
    bool guiltyKnown = false;
    uint64_t priorAttempts = 0ull;
    {
        ScopedLock rl(gRingLock);
        emitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        const uint64_t retired = gfx_seq_read();
        if (!isDiag && retired >= emitted) {
            ScopedLock hl(gHangLock);
            gHang.hung        = false;
            gHang.lastRetired = retired;
            gHang.tProgress   = n1c_now_ns();
            return kIOReturnSuccess;
        }
        priorAttempts = recovery_budget_used_now();
        if (guiltySlot < kMaxSessions && guiltyId != 0u) {
            guiltyKnown = true;
        } else {
            const rdna4native::g2::Guilty g = rdna4native::g2::guilty_of(gOwners, retired, emitted);
            if (g.known && g.slot != rdna4native::g2::kOwnerKernel && g.slot < kMaxSessions) {
                guiltyKnown = true;
                guiltySlot  = g.slot;
                guiltyId    = g.sessId;
                resetVmid   = g.vmid;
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
        const uint32_t act = rdna4native::g2::stall_action_budgeted(
            multi_on(), guiltyKnown, guiltySlot, isUser,
            mes_timeout_seen(), /*g1Holds=*/false, priorAttempts);
        if (act != rdna4native::g2::kStallRecover) {
            AMDGPU_LOG("hang", "g2_recover: latching HUNG (why=%s slot=%u id=%u ws=%u attempts=%llu)",
                       why ? why : "?", guiltySlot, guiltyId, isWs ? 1u : 0u,
                       static_cast<unsigned long long>(priorAttempts));
            hang_announce(why ? why : "g2-stall-latch");
            return kIOReturnAborted;
        }
    }

    // Record app-policy strike outside ring/VMID locks (gSessionTableLock).
    if (isUser && gs->isApp && gs->appKey != 0ull) {
        n1c_video_strike(gs->appKey);
    }

    const char *failTag = nullptr;
    uint64_t lostFrom = 0ull;
    uint32_t sessionsHit = 0u;
    if (isWs) {
        resetVmid = kNativeVmid;
    } else if (isUser && resetVmid == 0u) {
        resetVmid = __atomic_load_n(&gs->boundVmid, __ATOMIC_ACQUIRE);
    }

    // 2 s draw/dispatch hang wave termination via SQ_CMD (CMD=5 HOST_TRAP):
    // Runs strictly under Rank-0 ScopedGfxOffGuard + rlc_safe_mode + gfx_index_mutex
    // (never inside gVramPoolLock, gVmidLock, or gRingLock). If trapping the guilty
    // VMID's waves drains the stuck fence without needing a full KGQ reset, record the
    // aborted-fence timeout for guilty non-WindowServer clients ONLY (Decision 8 exempts WS).
    if (!isDiag && n1c_sq_trap_on() && resetVmid >= 1u && resetVmid < 16u) {
        bool trapDrained = false;
        uint32_t trapPulses = 0u;
        uint64_t trapRetired = 0ull;
        {
            ScopedGfxOffGuard trapGuard(*gCtx->dev);
            if (trapGuard.ok()) {
                uint64_t targetSeq = emitted;
                auto gfxReached = [](void *ctx) -> bool {
                    return gfx_seq_read() >= *static_cast<const uint64_t *>(ctx);
                };
                const kern_return_t trapKr = mes_trap_vmid_waves_until(
                    *gCtx->dev, resetVmid, garnet_sq_trap::kSqTrapHangPulseMaxMs,
                    gfxReached, &targetSeq, &trapPulses, /*callerHoldsGfxOff=*/true);
                if (trapKr == kIOReturnSuccess) {
                    trapDrained = true;
                    trapRetired = gfx_seq_read();
                    const uint64_t recNowNs = n1c_now_ns();
                    {
                        ScopedLock hl(gHangLock);
                        gHang.hung        = false;
                        gHang.lastRetired = trapRetired;
                        gHang.tProgress   = recNowNs;
                    }
                    gmc_clear_vm_faults_awake(*gCtx->dev, gCtx->gmc);
                    if (garnet_sq_trap::sq_trap_should_report_aborted_fence(isUser, isWs, resetVmid)) {
                        uint64_t curAborted = __atomic_load_n(&gs->sqTrapAbortedSeq, __ATOMIC_ACQUIRE);
                        if (curAborted == 0ull || emitted < curAborted) {
                            __atomic_store_n(&gs->sqTrapAbortedSeq, emitted, __ATOMIC_RELEASE);
                        }
                        __atomic_store_n(&gs->guilty, true, __ATOMIC_RELEASE);
                        __atomic_fetch_add(&gSqTrapAbortsTotal, 1ull, __ATOMIC_RELEASE);
                    }
                } else {
                    AMDGPU_LOG("hang", "sq-trap: waves vmid=%u did not drain after %u pulses (kr=%#x); falling back to KGQ reset",
                               resetVmid, trapPulses, trapKr);
                }
            }
        }
        if (trapDrained) {
            AMDGPU_LOG("hang", "sq-trap: ended hung waves vmid=%u slot=%u id=%u ws=%u pulses=%u retired=%llu/%llu (%s)",
                       resetVmid, guiltySlot, guiltyId, isWs ? 1u : 0u, trapPulses,
                       static_cast<unsigned long long>(trapRetired),
                       static_cast<unsigned long long>(emitted),
                       why ? why : "?");
            n1c_irq_notify();
            return kIOReturnSuccess;
        }
    }

    {
        ScopedGfxOffGuard gfxGuard(*gCtx->dev);
        if (!gfxGuard.ok()) {
            ++gG2Stat.attempts;
            recovery_budget_charge_now();
            AMDGPU_LOG("hang", "g2_recover: GFXOFF guard failed (%#x)", gfxGuard.status());
            hang_announce("g2-gfxoff-failed");
            return kIOReturnAborted;
        }

        // Poison guilty session and park its VMID under gVmidLock BEFORE taking gRingLock.
        // WindowServer only loses the jobs in the ring; refusing its later work would end the desktop.
        if (isUser && !isWs) {
            __atomic_store_n(&gs->poisoned, true, __ATOMIC_RELEASE);
            __atomic_store_n(&gs->guilty, true, __ATOMIC_RELEASE);
            ScopedLock vl(gVmidLock);
            const uint32_t bv = __atomic_load_n(&gs->boundVmid, __ATOMIC_ACQUIRE);
            if (bv != 0u) resetVmid = bv;
            const bool stillOwns = (bv != 0u) &&
                gVmidPool.ownerOf(bv) == reinterpret_cast<uintptr_t>(gs);
            if (stillOwns && gParkRootPa != 0ull) {
                (void)program_root_locked(bv, gParkRootPa);
            }
        }

        ScopedLock rl(gRingLock);
        // The poller and fence waiter can both observe the same stall. Keep
        // submissions made after the first successful reset on the new queue.
        if (n1c_hung()) return kIOReturnAborted;
        if (!isDiag && gfx_seq_read() >= emitted) return kIOReturnSuccess;
        ++gG2Stat.attempts;
        recovery_budget_charge_now();
        emitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);

        auto &dev = *gCtx->dev;
        auto &cp  = gCtx->cp;
        auto &mes = gCtx->mes;

        // Reset and re-map KGQ via MES, passing guilty VMID (not hardcoded 0).
        // Outer gfxGuard already holds GFXOFF disallowed; pass callerHoldsGfxOff=true
        // so MES/CP helpers never nest SmuSeq inside gRingLock.
        const kern_return_t resetKr = mes_reset_legacy_gfx_queue(
            dev, mes, 0u, 0u, resetVmid, cp.mqd_bus, cp.doorbell_index, cp.wptr_gpu_addr,
            /*callerHoldsGfxOff=*/true);
        const uint32_t rmFlags = mes_remove_after_reset_flags(resetKr == kIOReturnSuccess, mes.sched_version);
        const kern_return_t rmKr = mes_remove_hw_queue_flags(
            dev, mes, kMESQueueType_GFX, 0u, 0u, cp.doorbell_index, rmFlags,
            /*callerHoldsGfxOff=*/true);
        if (rmKr != kIOReturnSuccess) {
            ++gG2Stat.failReset;
            failTag = "g2-remove-failed";
        }

        if (!failTag) {
            // Refill ring with Type-3 NOPs (never 0x00000000 Type-0 register writes).
            if (cp.ring_cpu) {
                auto *ring = static_cast<volatile uint32_t *>(cp.ring_cpu);
                for (uint32_t i = 0u; i < cp.ring_size_dwords; ++i) {
                    ring[i] = cp_p3_nop1();
                }
                sysmem_wmb();
            }
            cp.wptr = 0ull;
            if (cp.rptr_cpu) *cp.rptr_cpu = 0u;
            if (cp.wb_cpu) {
                *reinterpret_cast<volatile uint64_t *>(
                    static_cast<uint8_t *>(cp.wb_cpu) + kCPWBOffsetWptr) = 0ull;
            }
            const kern_return_t mqdKr = cp_gfx_mqd_init(dev, cp);
            const kern_return_t mapKr = (mqdKr == kIOReturnSuccess)
                ? cp_map_gfx_kgq_mes(dev, cp, mes, /*callerHoldsGfxOff=*/true)
                : mqdKr;
            if (mapKr != kIOReturnSuccess) {
                ++gG2Stat.failMap;
                failTag = "g2-remap-failed";
            }
        }

        if (!failTag) {
            const kern_return_t probeKr = cp_ring_test(dev, cp, 500000ull, /*callerHoldsGfxOff=*/true);
            if (probeKr != kIOReturnSuccess) {
                ++gG2Stat.failProbe;
                failTag = "g2-probe-failed";
            }
        }

        if (!failTag) {
            lostFrom = gfx_seq_read();
            if (volatile uint64_t *slot = gfx_seq_slot()) {
                *slot = emitted;
                sysmem_wmb();
            }
            __atomic_store_n(&gGfxRetired, emitted, __ATOMIC_RELEASE);
            const uint64_t recNowNs = n1c_now_ns();
            __atomic_store_n(&gWc, cp.wptr, __ATOMIC_RELEASE);
            {
                ScopedLock hl(gHangLock);
                gHang.hung        = false;
                gHang.lastRetired = emitted;
                gHang.tProgress   = recNowNs;
                sessionsHit = rdna4native::g2::reset_impact_note(gResetImpact, gOwners, lostFrom, emitted);
            }
            ++gG2Stat.ok;
            gmc_clear_vm_faults_awake(dev, gCtx->gmc);
            garnet_telem::ring_acct_reset(gGfxAcct, emitted, recNowNs);
        }
    }

    // Release gRingLock BEFORE hang_announce / timeline completion / n1c_irq_notify to avoid AB-BA lock inversion.
    if (failTag) {
        hang_announce(failTag);
        return kIOReturnAborted;
    }
    gTimelineMgr.completeOnRingReset(/*ringKind=*/0u, emitted);
    n1c_irq_notify();
    n1c_notify_gpu_restart(kRestartRingGfx, guiltyPid, why ? why : "gfx-reset");
    AMDGPU_LOG("hang", "g2_recover OK why=%s guiltySlot=%u id=%u vmid=%u dropped jobs=%llu sessions=%u",
               why ? why : "?", guiltySlot, guiltyId, resetVmid,
               static_cast<unsigned long long>(emitted > lostFrom ? emitted - lostFrom : 0ull), sessionsHit);
    return kIOReturnSuccess;
}

IOReturn hang_from_wait(uint32_t ringKind, uint32_t suspectSlot, uint32_t suspectId, const char *why) {
    if (n1c_hung()) return kIOReturnAborted;
    if (ringKind == 1u) {
        const IOReturn rc = kcq_recover(why, suspectSlot, suspectId);
        return (rc == kIOReturnSuccess) ? kIOReturnTimeout : rc;
    }
    if (!gCtx || !gCtx->mes.sched_ucode_loaded) {
        hang_announce(why ? why : "gfx-hang-no-mes");
        return kIOReturnAborted;
    }
    const IOReturn rc = g2_recover(why, suspectSlot, suspectId);
    return (rc == kIOReturnSuccess) ? kIOReturnTimeout : rc;
}

IOReturn gpu_gate(Session *s) {
    if (n1c_hung()) return kIOReturnAborted;
    if (s && (__atomic_load_n(&s->poisoned, __ATOMIC_ACQUIRE) ||
              __atomic_load_n(&s->faulted, __ATOMIC_ACQUIRE))) {
        return kIOReturnAborted;
    }
    return kIOReturnSuccess;
}

namespace {

// Executes off irqWorkLoop inside utcl2_async_recover_cb where ScopedGfxOffGuard
// (blocking SMU DisallowGfxOff RPC) and ranked locks (gRingLock/gKcqRingLock/gVmidLock)
// are safe and strictly ordered.
void process_utcl2_fault_async(rdna4utcl2::Utcl2FaultPacket pkt) {
    if (!pkt.valid || !gCtx || !gCtx->dev || !gVmidLock) return;

    const uint64_t nowNs = n1c_now_ns();
    bool gfxStalled = false;
    bool kcqStalled = false;
    const uint64_t budgetUsed = recovery_budget_used_now();
    uint32_t umqOwnerSlot   = kMaxSessions;
    uint64_t umqOwnerTok    = 0ull;
    bool     umqEvictedHit  = false;
    bool     umqPasidHit    = false;

    rdna4utcl2::FaultDecision decision {};
    uint32_t ownerSlot = kMaxSessions;
    uint32_t ownerSessId = 0u;
    bool newlyQuarantined = false;

    {
        // Hold ONE outer ScopedGfxOffGuard outside all inner locks so neither gVmidLock,
        // gRingLock, gKcqRingLock, nor gTlbLock ever wraps a blocking SMU RPC.
        ScopedGfxOffGuard gfxGuard(*gCtx->dev);
        const bool mmioAwake = gfxGuard.ok();

        // Read GFX12 GCVM_L2_PROTECTION_FAULT_STATUS_LO32/HI32 BEFORE clearing so
        // hardware FED/UCE/permission flags are observed accurately.
        if (mmioAwake) {
            uint32_t faultLo = 0u, faultHi = 0u;
            fault_snap_awake(&faultLo, &faultHi, nullptr);
            rdna4utcl2::apply_mmio_fault_status(pkt, faultLo, faultHi);
        }

        // Inspect ring owner logs and recovery counters under their owning ring locks
        // (respecting gRingLock/gKcqRingLock -> gHangLock order; never nested inside gVmidLock).
        {
            ScopedLock rl(gRingLock);
            const uint64_t gfxE = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
            const uint64_t gfxR = gfx_seq_read();
            const rdna4native::g2::Guilty gGfx = rdna4native::g2::guilty_of(gOwners, gfxR, gfxE);
            if (gGfx.known && gGfx.vmid == pkt.vmid) {
                const uint64_t gfxThreshNs = gfx_hang_threshold_ns(gfxR);
                ScopedLock hl(gHangLock);
                gfxStalled = hang_detect(gHang, gfxR, gfxE, nowNs, gfxThreshNs);
            }
        }
        {
            ScopedLock kl(gKcqRingLock);
            const uint64_t kcqE = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
            const uint64_t kcqR = kcq_seq_read();
            const rdna4native::g2::Guilty gKcq = rdna4native::g2::guilty_of(gKcqOwners, kcqR, kcqE);
            if (gKcq.known && gKcq.vmid == pkt.vmid) {
                const uint64_t kcqThreshNs = kcq_hang_threshold_ns(kcqR);
                ScopedLock hl(gHangLock);
                kcqStalled = hang_detect(gKcqHang, kcqR, kcqE, nowNs, kcqThreshNs);
            }
        }

        // Resolve MES UMQ PASID owner BEFORE acquiring gVmidLock so gMesUmq.lock_ never nests inside gVmidLock.
        umqPasidHit =
            rdna4utcl2::is_mes_vmid(pkt.vmid) &&
            gMesUmq.findSessionByPasid(pkt.pasid, &umqOwnerSlot, &umqOwnerTok, &umqEvictedHit);

        {
            ScopedLock vl(gVmidLock);
            Session *ownerSess = nullptr;
            bool mesUmqOwner = false;
            bool alreadyQuarantined = false;
            if (rdna4utcl2::is_mes_vmid(pkt.vmid)) {
                if (umqPasidHit && umqEvictedHit) {
                    mesUmqOwner = true;
                    alreadyQuarantined = true;
                } else if (umqPasidHit && umqOwnerSlot < kMaxSessions) {
                    Session *cand = __atomic_load_n(&gSlot[umqOwnerSlot], __ATOMIC_ACQUIRE);
                    if (cand && cand->open) {
                        const uint32_t cid = __atomic_load_n(&cand->id, __ATOMIC_ACQUIRE);
                        const uint64_t ctok = (static_cast<uint64_t>(cand->slot) << 32) | cid;
                        if (cid != 0u && ctok == umqOwnerTok) {
                            ownerSess = cand;
                            mesUmqOwner = true;
                            alreadyQuarantined = __atomic_load_n(&cand->faulted, __ATOMIC_ACQUIRE);
                        } else {
                            mesUmqOwner = true;
                            alreadyQuarantined = true;
                        }
                    } else {
                        mesUmqOwner = true;
                        alreadyQuarantined = true;
                    }
                }
            } else {
                ownerSess = find_session_for_vmid_locked(pkt.vmid);
                alreadyQuarantined = gUtcl2Quarantine.is_quarantined(pkt.vmid);
            }

            const bool sqTrapOn = n1c_sq_trap_on();
            uint32_t recentTrapFaults = 0u;
            const bool trackTrapWindow =
                sqTrapOn && !pkt.fed && !pkt.uce &&
                pkt.vmid != rdna4utcl2::kKernelVmid &&
                !gfxStalled && !kcqStalled && !alreadyQuarantined &&
                (rdna4utcl2::is_user_vmid(pkt.vmid) ||
                 (rdna4utcl2::is_mes_vmid(pkt.vmid) && mesUmqOwner &&
                  !(ownerSess != nullptr && ownerSess->ws)));
            if (trackTrapWindow) {
                recentTrapFaults = gUtcl2Quarantine.note_trap_fault(
                    pkt.vmid, pkt, nowNs, pkt.coalescedCount);
            }

            rdna4utcl2::FaultContext fctx {};
            fctx.ownerFound          = (ownerSess != nullptr);
            fctx.ownerIsWs           = (ownerSess != nullptr) && ownerSess->ws;
            fctx.mesUmqOwnerFound    = mesUmqOwner;
            fctx.alreadyQuarantined  = alreadyQuarantined;
            fctx.gfxRingStalled      = gfxStalled;
            fctx.kcqRingStalled      = kcqStalled;
            fctx.mesAvailable        = gCtx->mes.sched_ucode_loaded;
            fctx.gfxRecoveryAttempts = budgetUsed;
            fctx.kcqRecoveryAttempts = budgetUsed;
            fctx.maxRecoveries       = rdna4native::g2::kMaxAutoRecoveries;
            fctx.sqTrapActive        = sqTrapOn;
            fctx.recentTrapFaults    = recentTrapFaults;
            fctx.burstStormThreshold = rdna4utcl2::kDefaultBurstStormThreshold;

            decision = rdna4utcl2::decide_fault_action(pkt, fctx);

            if (ownerSess) {
                ownerSlot   = ownerSess->slot;
                ownerSessId = __atomic_load_n(&ownerSess->id, __ATOMIC_ACQUIRE);
                if (decision.recordTrapTelemetry) {
                    __atomic_store_n(&ownerSess->lastFaultAddr, pkt.addr, __ATOMIC_RELAXED);
                    __atomic_store_n(&ownerSess->lastFaultProt, static_cast<uint32_t>(pkt.prot), __ATOMIC_RELAXED);
                    __atomic_fetch_add(&ownerSess->trapFaultCount,
                                       pkt.coalescedCount != 0u ? pkt.coalescedCount : 1u,
                                       __ATOMIC_RELAXED);
                }
                if (decision.markSessionFaulted) {
                    __atomic_store_n(&ownerSess->lastFaultAddr, pkt.addr, __ATOMIC_RELAXED);
                    __atomic_store_n(&ownerSess->lastFaultProt, static_cast<uint32_t>(pkt.prot), __ATOMIC_RELAXED);
                    __atomic_store_n(&ownerSess->faulted, true, __ATOMIC_RELEASE);
                    __atomic_store_n(&ownerSess->poisoned, true, __ATOMIC_RELEASE);
                    __atomic_store_n(&ownerSess->guilty, true, __ATOMIC_RELEASE);
                }
            }

            if (decision.action == rdna4utcl2::FaultAction::EscalateFullHang) {
                gUtcl2Quarantine.note_escalation();
            } else if (decision.action == rdna4utcl2::FaultAction::IsolateMesUmq) {
                newlyQuarantined = true;
            } else if (decision.action != rdna4utcl2::FaultAction::Ignore &&
                       decision.action != rdna4utcl2::FaultAction::TrapContinue) {
                if (rdna4utcl2::is_pooled_user_vmid(pkt.vmid)) {
                    if (!ownerSess || !gVmidPool.quarantine(reinterpret_cast<uintptr_t>(ownerSess), pkt.vmid)) {
                        (void)gVmidPool.quarantineVmid(pkt.vmid);
                    }
                }
                const uint64_t drainGfxE = __atomic_load_n(&gGfxEmitted, __ATOMIC_SEQ_CST);
                const uint64_t drainKcqE = __atomic_load_n(&gKcqEmitted, __ATOMIC_SEQ_CST);
                newlyQuarantined = gUtcl2Quarantine.mark_quarantined(
                    pkt.vmid, ownerSlot, ownerSessId, pkt, drainGfxE, drainKcqE, nowNs);
                if (decision.parkVmidRoot && gParkRootPa != 0ull && mmioAwake) {
                    (void)program_root_locked(pkt.vmid, gParkRootPa);
                }
            }
        }

        if (decision.clearVmFaultRegs && mmioAwake) {
            gmc_clear_vm_faults_awake(*gCtx->dev, gCtx->gmc);
        }
    }

    if (decision.action == rdna4utcl2::FaultAction::EscalateFullHang) {
        AMDGPU_LOG("hang", "utcl2: fatal escalation vmid=%u reason=%u client=0x%02x pasid=%u addr=0x%llx prot=0x%02x rw=%u fed=%u uce=%u",
                   pkt.vmid, static_cast<uint32_t>(decision.escalationReason),
                   pkt.clientId, pkt.pasid,
                   static_cast<unsigned long long>(pkt.addr), pkt.prot,
                   pkt.rw ? 1u : 0u, pkt.fed ? 1u : 0u, pkt.uce ? 1u : 0u);
        hang_announce(pkt.vmid == rdna4utcl2::kKernelVmid ? "utcl2-vmid0-kernel-fault" : "utcl2-fatal-fault");
        return;
    }

    if (decision.action == rdna4utcl2::FaultAction::Ignore ||
        decision.action == rdna4utcl2::FaultAction::TrapContinue) {
        return;
    }

    if (decision.action == rdna4utcl2::FaultAction::IsolateMesUmq) {
        AMDGPU_LOG("hang", "utcl2: isolated MES UMQ vmid=%u slot=%u id=%u client=0x%02x pasid=%u addr=0x%llx prot=0x%02x rw=%u",
                   pkt.vmid, ownerSlot, ownerSessId, pkt.clientId, pkt.pasid,
                   static_cast<unsigned long long>(pkt.addr), pkt.prot, pkt.rw ? 1u : 0u);
        n1c_irq_notify();
        if (ownerSlot < kMaxSessions && umqOwnerTok != 0ull) {
            __atomic_store_n(&gUtcl2FaultUmqTokens[ownerSlot], umqOwnerTok, __ATOMIC_RELEASE);
            schedule_utcl2_async_recovery(kUtcl2RecBitUmq, ownerSlot, ownerSessId);
        }
        return;
    }

    if (newlyQuarantined) {
        AMDGPU_LOG("hang", "utcl2: isolated vmid=%u slot=%u id=%u client=0x%02x pasid=%u addr=0x%llx prot=0x%02x rw=%u",
                   pkt.vmid, ownerSlot, ownerSessId, pkt.clientId, pkt.pasid,
                   static_cast<unsigned long long>(pkt.addr), pkt.prot, pkt.rw ? 1u : 0u);
    }
    n1c_irq_notify();

    if (decision.action == rdna4utcl2::FaultAction::QuarantineAndResetKcq) {
        schedule_utcl2_async_recovery(kUtcl2RecBitKcq, ownerSlot, ownerSessId);
    } else if (decision.action == rdna4utcl2::FaultAction::QuarantineAndResetGfx) {
        schedule_utcl2_async_recovery(kUtcl2RecBitGfx, ownerSlot, ownerSessId);
    }
}

} // namespace

void n1c_utcl2_init() {
    if (__atomic_load_n(&gUtcl2RecoverCall, __ATOMIC_ACQUIRE) != nullptr) return;
    thread_call_t created = thread_call_allocate(&utcl2_async_recover_cb, nullptr);
    if (created &&
        !OSCompareAndSwapPtr(nullptr, created, reinterpret_cast<void *volatile *>(&gUtcl2RecoverCall))) {
        (void)thread_call_free(created);
    }
}

// Runs inside ih_drain on irqWorkLoop: MUST remain non-blocking with zero GC MMIO,
// zero ScopedGfxOffGuard/SmuSeq, and zero outer ring/VMID lock acquisitions.
void n1c_handle_utcl2_fault(const IHEntry &entry) {
    rdna4utcl2::Utcl2FaultPacket pkt {};
    if (!rdna4utcl2::decode_ih_fault_fields(
            entry.client_id, entry.src_id, entry.ring_id,
            entry.vmid, entry.vmid_src, entry.timestamp,
            entry.pasid, entry.node_id, entry.src_data, &pkt)) {
        return;
    }
    if (!gCtx || !gCtx->dev || !gVmidLock || !gHangLock) return;

    {
        ScopedLock hl(gHangLock);
        bool duplicate = false;
        for (uint32_t i = 0u; i < gUtcl2FaultCount; ++i) {
            auto &q = gUtcl2FaultQueue[(gUtcl2FaultHead + i) % kUtcl2FaultQueueCap];
            if (q.vmid == pkt.vmid &&
                (!rdna4utcl2::is_mes_vmid(pkt.vmid) || q.pasid == pkt.pasid)) {
                if (q.coalescedCount < 0xFFFFFFFFu) ++q.coalescedCount;
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            if (gUtcl2FaultCount < kUtcl2FaultQueueCap) {
                const uint32_t tail = (gUtcl2FaultHead + gUtcl2FaultCount) % kUtcl2FaultQueueCap;
                gUtcl2FaultQueue[tail] = pkt;
                ++gUtcl2FaultCount;
            } else {
                gUtcl2FaultOverflow = true;
            }
        }
    }

    schedule_utcl2_async_recovery(kUtcl2RecBitFault, kMaxSessions, 0u);
}

void n1c_utcl2_shutdown() {
    __atomic_store_n(&gUtcl2RecoverStopping, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&gUtcl2RecoverMask, 0u, __ATOMIC_RELEASE);
    for (uint32_t s = 0u; s < kMaxSessions; ++s) {
        __atomic_store_n(&gUtcl2FaultUmqTokens[s], 0ull, __ATOMIC_RELEASE);
    }
    if (gHangLock) {
        ScopedLock hl(gHangLock);
        gUtcl2FaultHead = 0u;
        gUtcl2FaultCount = 0u;
        gUtcl2FaultOverflow = false;
    }
    thread_call_t call = __atomic_exchange_n(&gUtcl2RecoverCall, static_cast<thread_call_t>(nullptr), __ATOMIC_ACQ_REL);
    if (call) {
        (void)thread_call_cancel(call);
        for (uint32_t waitMs = 0u; waitMs < 2000u; ++waitMs) {
            if (__atomic_load_n(&gUtcl2RecoverInFlight, __ATOMIC_SEQ_CST) == 0u) break;
            IOSleep(1);
        }
        (void)thread_call_free(call);
    }
    __atomic_store_n(&gUtcl2RecoverStopping, 0u, __ATOMIC_RELEASE);
}

uint32_t n1c_reclaim_quarantined_vmids() {
    if (!gCtx || !gCtx->dev || !gVmidLock || n1c_hung()) return 0u;
    const uint64_t gfxR = gfx_seq_read();
    const uint64_t kcqR = kcq_seq_read();
    uint32_t reclaimed = 0u;

    ScopedGfxOffGuard gfxGuard(*gCtx->dev);
    if (!gfxGuard.ok()) return 0u;
    ScopedLock vl(gVmidLock);
    for (uint32_t vmid = kNativeVmid + 1u; vmid <= rdna4utcl2::kLastUserVmid; ++vmid) {
        if (!gUtcl2Quarantine.is_quarantined(vmid)) continue;
        const auto &ent = gUtcl2Quarantine.entries[vmid];
        bool sessionUnbound = true;
        if (ent.ownerSlot < kMaxSessions && ent.ownerSessionId != 0u) {
            Session *s = __atomic_load_n(&gSlot[ent.ownerSlot], __ATOMIC_ACQUIRE);
            if (s && __atomic_load_n(&s->id, __ATOMIC_ACQUIRE) == ent.ownerSessionId &&
                __atomic_load_n(&s->boundVmid, __ATOMIC_ACQUIRE) == vmid) {
                sessionUnbound = false;
            }
        }
        if (!gVmidPool.quarantineDrained(vmid) ||
            !gUtcl2Quarantine.can_reclaim(vmid, gfxR, kcqR, sessionUnbound)) continue;

        if (gParkRootPa != 0ull && program_root_locked(vmid, gParkRootPa) != kIOReturnSuccess) {
            continue;
        }
        if (gUtcl2Quarantine.reclaim(vmid, gfxR, kcqR, sessionUnbound)) {
            (void)gVmidPool.reclaimQuarantined(vmid);
            ++reclaimed;
        }
    }
    return reclaimed;
}

// ---- G1 / G2 diagnostic verbs ----------------------------------------------
IOReturn n1c_g1_verb(uint32_t action, uint64_t arg, BringupContext &ctx, uint64_t *o) {
    (void)ctx;
    if (!o) return kIOReturnBadArgument;
    // Always allow read-only hangstat (arg == 0) without requiring garnet-g1=1.
    // Gate destructive reset triggers (arg == 1 / 2) behind n1c_g1_latched_on().
    if (arg != 0ull) {
        if (!n1c_g1_latched_on()) return kIOReturnUnsupported;
        if (action != rdna4native::g1::kActHangDiag || (arg != 1ull && arg != 2ull)) {
            return kIOReturnBadArgument;
        }
    }
    o[0] = n1c_hung() ? 1ull : 0ull;
    o[1] = gG2Stat.attempts;
    o[2] = gG2Stat.ok;
    o[3] = gKcqResetStat.attempts;
    o[4] = gKcqResetStat.ok;
    if (action == rdna4native::g1::kActHangDiag && arg == 1ull) {
        return g2_recover("g1-diag-trigger", kMaxSessions, 0u);
    }
    if (action == rdna4native::g1::kActHangDiag && arg == 2ull) {
        return kcq_recover("g1-diag-kcq", kMaxSessions, 0u);
    }
    return kIOReturnSuccess;
}

IOReturn n1c_g2_stat(uint64_t page, uint64_t *o) {
    if (!o) return kIOReturnBadArgument;
    if (page == 0ull) {
        o[0] = n1c_hung() ? 1ull : 0ull;
        o[1] = gG2Stat.attempts;
        o[2] = gG2Stat.ok;
        o[3] = gG2Stat.failReset;
        o[4] = gG2Stat.failMap;
        o[5] = gG2Stat.failProbe;
        o[6] = gKcqResetStat.attempts;
        o[7] = gKcqResetStat.ok;
    } else if (page == 2ull) {
        // Jobs dropped by successful resets, over all sessions.
        ScopedLock hl(gHangLock);
        o[0] = gResetImpact.resets;
        o[1] = gResetImpact.jobs;
        o[2] = gResetImpact.sessions;
        o[3] = gResetImpact.unattributed;
        o[4] = o[5] = o[6] = o[7] = 0ull;
    } else if (page >= kResetImpactSlotPage && page < kResetImpactSlotPage + kMaxSessions) {
        // The same for the session that last lost jobs in one slot.
        const uint32_t slot = static_cast<uint32_t>(page - kResetImpactSlotPage);
        ScopedLock hl(gHangLock);
        o[0] = gResetImpact.sessId[slot];
        o[1] = gResetImpact.sessJobs[slot];
        o[2] = gResetImpact.lastReset[slot];
        o[3] = o[4] = o[5] = o[6] = o[7] = 0ull;
    } else {
        o[0] = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        o[1] = gfx_seq_read();
        o[2] = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
        o[3] = kcq_seq_read();
        o[4] = __atomic_load_n(&gActiveSessions, __ATOMIC_ACQUIRE);
        o[5] = __atomic_load_n(&gGlobalPrtMaps, __ATOMIC_RELAXED);
        o[6] = __atomic_load_n(&gGpuTotalBusyNs, __ATOMIC_RELAXED);
        o[7] = n1c_hung() ? 1ull : 0ull;
    }
    return kIOReturnSuccess;
}

} // namespace amdgpu
