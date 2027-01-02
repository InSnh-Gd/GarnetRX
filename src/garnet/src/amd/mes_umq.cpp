// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// MES 12.1 User-Mode Queue (UMQ) manager: multi-queue per session (up to 2
// queues sharing one exclusive BAR2 Page >= 1 and one process_context_addr),
// VMID-0 GART wptr/rptr mappings, and zero-MMIO sysmem busy inspection.

#include "mes_umq.hpp"
#include "amdgpu_log.h"

#ifdef KERNEL
#include "amdgpu_smu.h"
#include <IOKit/IOLib.h>
#include <string.h>
#else
#include <cstdlib>
#include <cstring>
#endif

namespace amdgpu {
namespace mes_umq {

namespace {

uint32_t *alloc_saved_mqd() {
#ifdef KERNEL
    return static_cast<uint32_t *>(IOMalloc(GARNET_UMQ_PAGE_BYTES));
#else
    return static_cast<uint32_t *>(std::malloc(GARNET_UMQ_PAGE_BYTES));
#endif
}

void free_saved_mqd(uint32_t *&buf) {
    if (!buf) return;
#ifdef KERNEL
    IOFree(buf, GARNET_UMQ_PAGE_BYTES);
#else
    std::free(buf);
#endif
    buf = nullptr;
}

kern_return_t pure_rc_to_kr(uint32_t rc) {
    switch (rc) {
    case GARNET_UMQ_OK:            return kIOReturnSuccess;
    case GARNET_UMQ_ERR_NO_MEMORY: return kIOReturnNoMemory;
    case GARNET_UMQ_ERR_NO_RES:    return kUmqKrNoResources;
    case GARNET_UMQ_ERR_BAD_ARG:   return kIOReturnBadArgument;
    case GARNET_UMQ_ERR_UNSUPP:    return kIOReturnUnsupported;
    case GARNET_UMQ_ERR_BUSY:      return kUmqKrBusy;
    case GARNET_UMQ_ERR_NOT_READY: return kIOReturnNotReady;
    case GARNET_UMQ_ERR_NOT_PERM:  return kUmqKrNotPermitted;
    case GARNET_UMQ_ERR_ABORTED:   return kUmqKrAborted;
    case GARNET_UMQ_ERR_NOT_FOUND: return kIOReturnNotFound;
    default:                       return kIOReturnBadArgument;
    }
}

uint32_t mes_queue_type_for(uint32_t abiType) {
    return (abiType == RDNA4N_UMQ_TYPE_COMPUTE) ? kMESQueueType_COMPUTE : kMESQueueType_GFX;
}

bool control_backing_valid(const UmqControlBacking &ctrl) {
    if (ctrl.wptrPhysPage == 0ull || (ctrl.wptrPhysPage & (GARNET_UMQ_PAGE_BYTES - 1ull)) != 0ull) {
        return false;
    }
    if (ctrl.rptrPhysPage == 0ull || (ctrl.rptrPhysPage & (GARNET_UMQ_PAGE_BYTES - 1ull)) != 0ull) {
        return false;
    }
    if ((ctrl.wptrPageOff & 7u) != 0u || ctrl.wptrPageOff > GARNET_UMQ_PAGE_BYTES - 8u) {
        return false;
    }
    if ((ctrl.rptrPageOff & 7u) != 0u || ctrl.rptrPageOff > GARNET_UMQ_PAGE_BYTES - 8u) {
        return false;
    }
    return ctrl.rptrCpu != nullptr && ctrl.wptrCpu != nullptr;
}

struct ScopedUmqLock {
    IOLock *l { nullptr };
    explicit ScopedUmqLock(IOLock *lk) : l(lk) { if (l) IOLockLock(l); }
    ~ScopedUmqLock() { if (l) IOLockUnlock(l); }
    ScopedUmqLock(const ScopedUmqLock &) = delete;
    ScopedUmqLock &operator=(const ScopedUmqLock &) = delete;
};

// Scoped GFXOFF guard for MES 12.1 UMQ control-plane RPCs (ADD/RESET/REMOVE_QUEUE).
// Upstream Linux GFX12 (torvalds/linux drivers/gpu/drm/amd/amdgpu/mes_userqueue.c,
// amdgpu_userq.c, amdgpu_amdkfd.c:768-786, gfx_v12_0.c) does NOT hold DisallowGfxOff
// across mapped user-mode queue lifetimes: GFX12 RLC + NBIF 6.3.1 + MES 12.1 natively
// exit GFXOFF on BAR2 doorbell writes, so only kernel control-plane MES/GC accesses
// need a scoped guard while idle mapped UMQs allow autonomous GFXOFF entry.
#ifdef KERNEL
struct ScopedUmqGfxOff {
    const MesUmqHwOps &ops;
    ScopedGfxOffGuard  kernelGuard;
    kern_return_t      status   { kIOReturnSuccess };
    bool               hookHeld { false };

    ScopedUmqGfxOff(const MesUmqHwOps &hwOps, const DeviceContext &dev)
        : ops(hwOps), kernelGuard(dev, /*active=*/hwOps.gfxOffCtrl == nullptr) {
        if (ops.gfxOffCtrl) {
            status   = ops.gfxOffCtrl(ops.ctx, /*allow=*/false);
            hookHeld = (status == kIOReturnSuccess);
        } else {
            status = kernelGuard.status();
        }
    }
    ~ScopedUmqGfxOff() {
        if (hookHeld && ops.gfxOffCtrl) {
            (void)ops.gfxOffCtrl(ops.ctx, /*allow=*/true);
        }
    }
    bool ok() const { return status == kIOReturnSuccess; }
    bool kernelOwnsGfxOff() const { return ops.gfxOffCtrl == nullptr && ok(); }
    ScopedUmqGfxOff(const ScopedUmqGfxOff &) = delete;
    ScopedUmqGfxOff &operator=(const ScopedUmqGfxOff &) = delete;
};
#else
struct ScopedUmqGfxOff {
    const MesUmqHwOps &ops;
    kern_return_t      status   { kIOReturnSuccess };
    bool               hookHeld { false };

    ScopedUmqGfxOff(const MesUmqHwOps &hwOps, const DeviceContext &)
        : ops(hwOps) {
        if (ops.gfxOffCtrl) {
            status   = ops.gfxOffCtrl(ops.ctx, /*allow=*/false);
            hookHeld = (status == kIOReturnSuccess);
        }
    }
    ~ScopedUmqGfxOff() {
        if (hookHeld && ops.gfxOffCtrl) {
            (void)ops.gfxOffCtrl(ops.ctx, /*allow=*/true);
        }
    }
    bool ok() const { return status == kIOReturnSuccess; }
    bool kernelOwnsGfxOff() const { return false; }
    ScopedUmqGfxOff(const ScopedUmqGfxOff &) = delete;
    ScopedUmqGfxOff &operator=(const ScopedUmqGfxOff &) = delete;
};
#endif

} // namespace

kern_return_t MesUmqManager::init(const DeviceContext &dev, const MESContext &mes) {
    if (inited_) return kIOReturnSuccess;
    if (!hwOps_.addQueue && (!mes.pipe[0].inited || !mes.pipe[0].enabled)) {
        return kIOReturnNotReady;
    }
    if (garnet_umq_max_pages_for_bar2(dev.bar2Size) == 0u) {
        return kIOReturnUnsupported;
    }
    if (gartHooks_.baseMc == 0ull || !gartHooks_.mapPage || !gartHooks_.unmapPage) {
        return kIOReturnNotReady;
    }
    opLock_ = IOLockAlloc();
    if (!opLock_) return kIOReturnNoMemory;
    lock_ = IOLockAlloc();
    if (!lock_) {
        IOLockFree(opLock_);
        opLock_ = nullptr;
        return kIOReturnNoMemory;
    }

    bar2Size_ = dev.bar2Size;
    if (!sqTrapConfigured_) {
        sqTrapEnabled_   = true;
        sqTrapHandlerVa_ = GARNET_UMQ_SQ_TRAP_TBA_VA;
    }
    garnet_umq_table_init(&table_, bar2Size_);
    for (uint32_t s = 0u; s < GARNET_UMQ_MAX_SESSIONS; ++s) {
        sessionBacking_[s]     = UmqSessionBacking{};
        leakedSessionToken_[s] = 0ull;
        evictedPasid_[s]       = 0u;
    }
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        queueBacking_[i] = UmqQueueBacking{};
        savedMesIn_[i]   = MESAddQueueInput{};
    }
    syncActiveCountLocked();
    inited_ = true;
    return kIOReturnSuccess;
}

void MesUmqManager::shutdown(const DeviceContext &dev, GMCContext &gmc, MESContext &mes) {
    if (!inited_ || !lock_ || !opLock_) return;
    IOLockLock(opLock_);
    IOLockLock(lock_);
    const bool retain = table_.quarantined;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        if (!table_.slots[i].active) continue;
        const uint32_t sessSlot = table_.slots[i].session_slot;
        const uint32_t qType    = mes_queue_type_for(table_.slots[i].queue_type);
        const uint32_t dbOff    = table_.slots[i].doorbell_dword_offset;
        const uint64_t gangCtx  = table_.slots[i].gang_ctx_gpu_va;
        const bool wasMapped    = table_.slots[i].hw_mapped;
        UmqQueueBacking qb      = queueBacking_[i];
        table_.slots[i].hw_mapped = false;
        queueBacking_[i]        = UmqQueueBacking{};
        savedMesIn_[i]          = MESAddQueueInput{};
        IOLockUnlock(lock_);

        bool keepDma = retain;
        if (wasMapped && !retain) {
            ScopedUmqGfxOff gfxGuard(hwOps_, dev);
            if (!gfxGuard.ok() ||
                callRemoveQueue(dev, mes, qType, dbOff, gangCtx, 0u,
                                gfxGuard.kernelOwnsGfxOff()) != kIOReturnSuccess) {
                keepDma = true;
            }
        }
        if (qb.gartMapped) {
            unmapQueueGartPages(qb.wptrGartPageMc, qb.rptrGartPageMc, keepDma);
        }
        if (qb.allocated) {
            freeVram(gmc, qb.mqdGang, keepDma);
        }
        free_saved_mqd(qb.s3SavedMqd);

        VRAMAllocation procToFree {};
        bool retainProc = keepDma;
        IOLockLock(lock_);
        if (keepDma) {
            garnet_umq_tombstone_slot(&table_, i);
        }
        garnet_umq_release_slot(&table_, i);
        syncActiveCountLocked();
        releaseSessionProcCtxLocked(sessSlot, keepDma, &procToFree, &retainProc);
        IOLockUnlock(lock_);
        freeVram(gmc, procToFree, retainProc);
        IOLockLock(lock_);
    }

    // Drain any orphaned session procCtx backing (defensive cleanup).
    for (uint32_t s = 0u; s < GARNET_UMQ_MAX_SESSIONS; ++s) {
        if (!sessionBacking_[s].allocated) continue;
        const VRAMAllocation procToFree = sessionBacking_[s].procCtx;
        const bool retainProc = retain || sessionBacking_[s].retainOnRelease;
        sessionBacking_[s] = UmqSessionBacking{};
        IOLockUnlock(lock_);
        freeVram(gmc, procToFree, retainProc);
        IOLockLock(lock_);
    }

    inited_ = false;
    syncActiveCountLocked();
    IOLockUnlock(lock_);
    IOLockUnlock(opLock_);
    IOLockFree(lock_);
    lock_ = nullptr;
    IOLockFree(opLock_);
    opLock_ = nullptr;
}

bool MesUmqManager::isReady() const {
    return inited_ && !table_.quarantined && !table_.s3_quiesced && table_.max_pages > 0u;
}

bool MesUmqManager::isQuarantined() const {
    return table_.quarantined;
}

bool MesUmqManager::sessionSlotTombstoned(uint32_t sessionSlot) const {
    return sessionSlot < GARNET_UMQ_MAX_SESSIONS &&
           __atomic_load_n(&table_.session_tombstoned[sessionSlot], __ATOMIC_ACQUIRE);
}

uint32_t MesUmqManager::activeCount() const {
    return __atomic_load_n(&activeCountAtomic_, __ATOMIC_ACQUIRE);
}

bool MesUmqManager::hasQueue(uint64_t sessionToken, uint32_t queueId) const {
    if (!inited_ || !lock_ || sessionToken == 0ull || queueId == 0u) return false;
    IOLockLock(lock_);
    const bool found = (garnet_umq_find_by_id(&table_, sessionToken, queueId) != GARNET_UMQ_SLOT_NONE);
    IOLockUnlock(lock_);
    return found;
}

bool MesUmqManager::sessionHasLeakedQueue(uint64_t sessionToken) const {
    if (!inited_ || !lock_ || sessionToken == 0ull) return false;
    IOLockLock(lock_);
    bool leaked = false;
    for (uint32_t s = 0u; s < GARNET_UMQ_MAX_SESSIONS; ++s) {
        if (leakedSessionToken_[s] == sessionToken) {
            leaked = true;
            break;
        }
    }
    IOLockUnlock(lock_);
    return leaked;
}

bool MesUmqManager::findSessionByPasid(uint16_t pasid,
                                       uint32_t *outSessionSlot,
                                       uint64_t *outSessionToken,
                                       bool *outAlreadyEvicted) const {
    if (outSessionSlot)    *outSessionSlot    = GARNET_UMQ_SLOT_NONE;
    if (outSessionToken)   *outSessionToken   = 0ull;
    if (outAlreadyEvicted) *outAlreadyEvicted = false;
    if (!inited_ || !lock_ || pasid == 0u) return false;
    IOLockLock(lock_);
    const uint32_t gslot = garnet_umq_find_by_pasid(&table_, pasid);
    if (gslot != GARNET_UMQ_SLOT_NONE) {
        if (outSessionSlot)  *outSessionSlot  = table_.slots[gslot].session_slot;
        if (outSessionToken) *outSessionToken = table_.slots[gslot].session_token;
        IOLockUnlock(lock_);
        return true;
    }
    const uint32_t slot = garnet_umq_pasid_slot(pasid);
    if (slot < GARNET_UMQ_MAX_SESSIONS && evictedPasid_[slot] == pasid) {
        if (outSessionSlot)    *outSessionSlot    = slot;
        if (outAlreadyEvicted) *outAlreadyEvicted = true;
        IOLockUnlock(lock_);
        return true;
    }
    IOLockUnlock(lock_);
    return false;
}

bool MesUmqManager::anyBusy(uint32_t typeMask, uint64_t UmqQueueBacking::*mark, bool consumeProgress) {
    if (!inited_ || !lock_ || activeCount() == 0u) return false;
    IOLockLock(lock_);
    if (table_.quarantined || table_.s3_quiesced || table_.active_count == 0u) {
        IOLockUnlock(lock_);
        return false;
    }
    sysmem_rmb();
    bool busy = false;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        const GarnetUmqEntry &e = table_.slots[i];
        if (!e.active || !e.hw_mapped || (typeMask & (1u << e.queue_type)) == 0u) continue;
        UmqQueueBacking &b = queueBacking_[i];
        if (!b.rptrCpu || !b.wptrCpu) continue;
        const uint32_t rptr = *b.rptrCpu;
        const uint64_t wptr = *b.wptrCpu;
        bool moved = false;
        if (garnet_umq_ring_busy(rptr, wptr, e.ring_size_bytes, b.*mark, &moved)) {
            busy = true;
        }
        if (moved && consumeProgress) {
            b.*mark = wptr;
        }
    }
    IOLockUnlock(lock_);
    return busy;
}

bool MesUmqManager::anyQueueBusy(bool consumeProgress) {
    return anyBusy(kGfxMask | kComputeMask, &UmqQueueBacking::lastObservedWptr, consumeProgress);
}

bool MesUmqManager::anyGfxQueueBusy(bool consumeProgress) {
    return anyBusy(kGfxMask, &UmqQueueBacking::lastObservedWptr, consumeProgress);
}

bool MesUmqManager::anyComputeQueueBusy(bool consumeProgress) {
    return anyBusy(kComputeMask, &UmqQueueBacking::lastObservedComputeWptr, consumeProgress);
}

bool MesUmqManager::anyComputeQueuePending() {
    if (!inited_ || !lock_ || activeCount() == 0u) return false;
    IOLockLock(lock_);
    bool pending = false;
    if (!table_.quarantined && !table_.s3_quiesced) {
        sysmem_rmb();
        for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES && !pending; ++i) {
            const GarnetUmqEntry &e = table_.slots[i];
            const UmqQueueBacking &b = queueBacking_[i];
            if (!e.active || !e.hw_mapped || (kComputeMask & (1u << e.queue_type)) == 0u) continue;
            if (!b.rptrCpu || !b.wptrCpu) continue;
            pending = garnet_umq_ring_pending(*b.rptrCpu, *b.wptrCpu, e.ring_size_bytes);
        }
    }
    IOLockUnlock(lock_);
    return pending;
}

bool MesUmqManager::anyQueueBusyForGfxOff(bool consumeProgress) {
    return anyBusy(kGfxMask | kComputeMask, &UmqQueueBacking::lastObservedGfxOffWptr, consumeProgress);
}

void MesUmqManager::syncActiveCountLocked() {
    __atomic_store_n(&activeCountAtomic_, table_.active_count, __ATOMIC_RELEASE);
}

kern_return_t MesUmqManager::callAddQueue(const DeviceContext &dev, MESContext &mes,
                                          const MESAddQueueInput &in,
                                          bool callerHoldsGfxOff) {
    if (hwOps_.addQueue) {
        return hwOps_.addQueue(hwOps_.ctx, in);
    }
    return mes_add_hw_queue(dev, mes, in, callerHoldsGfxOff);
}

kern_return_t MesUmqManager::callResetQueue(const DeviceContext &dev, MESContext &mes,
                                            uint32_t queueType, uint32_t doorbellOffset,
                                            uint64_t gangContextAddr,
                                            bool callerHoldsGfxOff) {
    if (hwOps_.resetQueue) {
        return hwOps_.resetQueue(hwOps_.ctx, queueType, doorbellOffset, gangContextAddr);
    }
    if (!mes.pipe[0].inited || !mes.pipe[0].enabled) return kIOReturnNotReady;
    // A hung queue also stalls MES, so one that sits on an engine is reset through registers.
    const kern_return_t hqdKr = mes_reset_user_hqd(dev, queueType, doorbellOffset);
    if (hqdKr != kIOReturnNotFound) return hqdKr;
    MES_ResetQueue pkt{};
    pkt.header.u32All     = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::RESET,
                                           kMES_API_FRAME_DWORDS);
    pkt.flags             = kResetFlag_reset_queue_only;
    pkt.doorbell_offset   = doorbellOffset;
    pkt.queue_type        = queueType;
    return mes_submit_pkt(dev, mes, MESPipe::Sched,
                          reinterpret_cast<const uint32_t *>(&pkt),
                          offsetof(MES_ResetQueue, api_status) / 4u,
                          2000000u, callerHoldsGfxOff);
}

uint64_t MesUmqManager::findStuckGfxSession(const DeviceContext &dev, uint32_t sampleMs,
                                            uint32_t *outVmid) {
    if (outVmid) *outVmid = 0u;
    if (!inited_ || !lock_ || !opLock_ || activeCount() == 0u) return 0ull;
    ScopedUmqLock opGuard(opLock_);
    if (!inited_ || !lock_ || table_.s3_quiesced) return 0ull;
    ScopedUmqGfxOff gfxGuard(hwOps_, dev);
    if (!gfxGuard.ok()) return 0ull;

    const UserHqdState before = mes_mapped_gfx_hqd(dev);
    if (!before.active) return 0ull;
#ifdef KERNEL
    IOSleep(sampleMs);
#else
    (void)sampleMs;
#endif
    const UserHqdState now = mes_mapped_gfx_hqd(dev);
    if (!now.active || now.queue != before.queue || now.doorbell != before.doorbell || now.rptr != before.rptr) {
        return 0ull;
    }
    uint64_t token = 0ull;
    IOLockLock(lock_);
    for (const GarnetUmqEntry &e : table_.slots) {
        if (e.active && e.hw_mapped && e.queue_type == RDNA4N_UMQ_TYPE_GFX && e.doorbell_dword_offset == now.doorbell) {
            token = e.session_token;
            break;
        }
    }
    IOLockUnlock(lock_);
    if (token != 0ull && outVmid) *outVmid = now.vmid;
    return token;
}

kern_return_t MesUmqManager::callRemoveQueue(const DeviceContext &dev, MESContext &mes,
                                             uint32_t queueType, uint32_t doorbellOffset,
                                             uint64_t gangContextAddr, uint32_t flags,
                                             bool callerHoldsGfxOff) {
    if (hwOps_.removeQueue) {
        return hwOps_.removeQueue(hwOps_.ctx, queueType, 0u, 0u, doorbellOffset, gangContextAddr, flags);
    }
    if (!mes.pipe[0].inited || !mes.pipe[0].enabled) return kIOReturnNotReady;
    MES_RemoveQueue pkt{};
    pkt.header.u32All     = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::REMOVE_QUEUE,
                                           kMES_API_FRAME_DWORDS);
    pkt.doorbell_offset   = doorbellOffset;
    pkt.gang_context_addr = gangContextAddr;
    pkt.flags             = flags;
    pkt.pipe_id           = 0u;
    pkt.queue_id          = 0u;
    pkt.queue_type        = queueType;
    // MES waits for the running job of the queue and answers nothing meanwhile. A job that never ends has
    // to be stopped from outside; the owner of a queue that goes away does not need it any more.
    const MesStuckQueue stuck { queueType, doorbellOffset };
    return mes_submit_pkt(dev, mes, MESPipe::Sched,
                          reinterpret_cast<const uint32_t *>(&pkt),
                          offsetof(MES_RemoveQueue, api_status) / 4u,
                          1000000u, callerHoldsGfxOff,
                          /*teardownOwnsGfxOff=*/false, &stuck);
}

kern_return_t MesUmqManager::mapQueueGartPages(uint32_t globalSlot, uint64_t wptrPhys,
                                               uint64_t rptrPhys, uint64_t *outWptrPageMc,
                                               uint64_t *outRptrPageMc) {
    if (outWptrPageMc) *outWptrPageMc = 0ull;
    if (outRptrPageMc) *outRptrPageMc = 0ull;
    if (globalSlot >= GARNET_UMQ_MAX_QUEUES || gartHooks_.baseMc == 0ull ||
        !gartHooks_.mapPage || !gartHooks_.unmapPage) {
        return kIOReturnNotReady;
    }
    const uint64_t wptrPageMc =
        gartHooks_.baseMc +
        static_cast<uint64_t>(globalSlot * kGartPagesPerQueue + 0u) * GARNET_UMQ_PAGE_BYTES;
    const uint64_t rptrPageMc =
        gartHooks_.baseMc +
        static_cast<uint64_t>(globalSlot * kGartPagesPerQueue + 1u) * GARNET_UMQ_PAGE_BYTES;
    const kern_return_t wkr = gartHooks_.mapPage(gartHooks_.ctx, wptrPageMc, wptrPhys);
    if (wkr != kIOReturnSuccess) return wkr;
    const kern_return_t rkr = gartHooks_.mapPage(gartHooks_.ctx, rptrPageMc, rptrPhys);
    if (rkr != kIOReturnSuccess) {
        gartHooks_.unmapPage(gartHooks_.ctx, wptrPageMc);
        return rkr;
    }
    if (outWptrPageMc) *outWptrPageMc = wptrPageMc;
    if (outRptrPageMc) *outRptrPageMc = rptrPageMc;
    return kIOReturnSuccess;
}

void MesUmqManager::unmapQueueGartPages(uint64_t wptrPageMc, uint64_t rptrPageMc, bool retain) {
    if (retain || !gartHooks_.unmapPage) return;
    if (wptrPageMc != 0ull) gartHooks_.unmapPage(gartHooks_.ctx, wptrPageMc);
    if (rptrPageMc != 0ull) gartHooks_.unmapPage(gartHooks_.ctx, rptrPageMc);
}

bool MesUmqManager::allocVramZeroed(const DeviceContext &dev, GMCContext &gmc, uint64_t bytes,
                                    VRAMAllocation *outAlloc) {
    if (!outAlloc) return false;
    *outAlloc = VRAMAllocation{};
    if (!gmc.vram_alloc.is_inited()) return false;
    if (vramHooks_.lock) vramHooks_.lock(vramHooks_.ctx);
    const bool ok = gmc.vram_alloc.alloc(bytes, GARNET_UMQ_PAGE_BYTES, outAlloc);
    if (vramHooks_.unlock) vramHooks_.unlock(vramHooks_.ctx);
    if (!ok) return false;
    zeroVramRange(dev, gmc, *outAlloc, bytes);
    return true;
}

void MesUmqManager::zeroVramRange(const DeviceContext &dev, const GMCContext &gmc,
                                  const VRAMAllocation &a, uint64_t bytes) {
    if (a.size < bytes || a.gpu_va < gmc.vram_start) return;
    const uint64_t off = a.gpu_va - gmc.vram_start;
    if (dev.bar0 && bar0_range_ok(dev, off, bytes)) {
        bar0_memset_vram(dev, off, 0u, bytes);
        storeFence();
        (void)gmc_hdp_flush(dev);
    }
}

void MesUmqManager::populateMqdVramLocked(const DeviceContext &dev, const GMCContext &gmc,
                                          const GarnetUmqEntry &entry, const UmqQueueBacking &b,
                                          uint64_t initialPtr) {
    if (!b.allocated || b.mqdGang.size < kQueueVramBytes || b.mqdGang.gpu_va < gmc.vram_start) {
        return;
    }
    if (entry.queue_type == RDNA4N_UMQ_TYPE_COMPUTE) {
        garnet_umq_build_gfx12_compute_mqd(
            mqdScratch_, b.mqdGang.gpu_va, entry.ring_gpu_va, entry.ring_size_bytes,
            entry.rptr_gpu_va, entry.wptr_gpu_va, entry.eop_gpu_va,
            entry.doorbell_dword_offset);
    } else {
        garnet_umq_build_gfx12_gfx_mqd(
            mqdScratch_, b.mqdGang.gpu_va, entry.ring_gpu_va, entry.ring_size_bytes,
            entry.rptr_gpu_va, entry.wptr_gpu_va, entry.eop_gpu_va,
            entry.doorbell_dword_offset);
    }
    if (initialPtr != 0ull) {
        garnet_umq_sync_mqd_ptrs(mqdScratch_, entry.queue_type, entry.ring_size_bytes, initialPtr);
    }
    const uint64_t off = b.mqdGang.gpu_va - gmc.vram_start;
    if (dev.bar0 && bar0_range_ok(dev, off, GARNET_UMQ_PAGE_BYTES)) {
        bar0_memcpy_to_vram(dev, off, mqdScratch_, GARNET_UMQ_PAGE_BYTES);
        storeFence();
        (void)gmc_hdp_flush(dev);
    }
}

void MesUmqManager::freeVram(GMCContext &gmc, const VRAMAllocation &a, bool retain) {
    if (a.size == 0ull || retain || !gmc.vram_alloc.is_inited()) return;
    if (vramHooks_.lock) vramHooks_.lock(vramHooks_.ctx);
    gmc.vram_alloc.free(a);
    if (vramHooks_.unlock) vramHooks_.unlock(vramHooks_.ctx);
}

void MesUmqManager::releaseSessionProcCtxLocked(uint32_t sessionSlot, bool retain,
                                                VRAMAllocation *outFreeAlloc, bool *outRetain) {
    if (outFreeAlloc) *outFreeAlloc = VRAMAllocation{};
    if (outRetain)    *outRetain    = retain;
    if (sessionSlot >= GARNET_UMQ_MAX_SESSIONS) return;
    UmqSessionBacking &sb = sessionBacking_[sessionSlot];
    if (!sb.allocated) return;
    if (retain) sb.retainOnRelease = true;
    if (sb.refCount > 0u) sb.refCount--;
    if (sb.refCount == 0u) {
        if (outFreeAlloc) *outFreeAlloc = sb.procCtx;
        if (outRetain)    *outRetain    = sb.retainOnRelease || retain;
        sb = UmqSessionBacking{};
    }
}

// A submitted ADD_QUEUE that was never answered can still execute later, so everything it names
// (MQD, contexts, GART pages) must stay allocated. Any other error is the firmware's refusal.
static bool add_queue_unconfirmed(kern_return_t kr) {
    return kr == kIOReturnTimeout || kr == kIOReturnNotAttached;
}

kern_return_t MesUmqManager::createQueue(const DeviceContext &dev,
                                         GMCContext &gmc,
                                         MESContext &mes,
                                         uint32_t sessionSlot,
                                         uint64_t sessionToken,
                                         uint32_t processId,
                                         uint64_t rootPa,
                                         const rdna4n_umq_create_in &in,
                                         const UmqControlBacking &ctrl,
                                         rdna4n_umq_create_out *out) {
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out));
    if (!inited_ || !lock_ || !opLock_ || gartHooks_.baseMc == 0ull ||
        !gartHooks_.mapPage || !gartHooks_.unmapPage) {
        out->status = GARNET_UMQ_ERR_NOT_READY;
        return kIOReturnNotReady;
    }
    if (rootPa == 0ull || (rootPa & 0xFFFull) != 0ull || !control_backing_valid(ctrl)) {
        out->status = GARNET_UMQ_ERR_BAD_ARG;
        return kIOReturnBadArgument;
    }

    ScopedUmqLock opGuard(opLock_);
    if (!inited_ || !lock_) {
        out->status = GARNET_UMQ_ERR_NOT_READY;
        return kIOReturnNotReady;
    }

    uint32_t gslot = GARNET_UMQ_SLOT_NONE;
    uint32_t qid = 0u, pageIdx = 0u, inPageOff = 0u, dbDw = 0u;
    uint64_t dbByte = 0ull;
    uint64_t procCtxVa = 0ull;
    bool needProcCtxAlloc = false;
    bool procCtxRefHeld = false;

    IOLockLock(lock_);
    const uint32_t rrc = garnet_umq_reserve(&table_, sessionSlot, sessionToken, &in, &gslot);
    if (rrc != GARNET_UMQ_OK) {
        IOLockUnlock(lock_);
        out->status = rrc;
        return pure_rc_to_kr(rrc);
    }
    UmqSessionBacking &sb = sessionBacking_[sessionSlot];
    if (sb.allocated) {
        if (sb.sessionToken != sessionToken) {
            garnet_umq_release_slot(&table_, gslot);
            syncActiveCountLocked();
            IOLockUnlock(lock_);
            out->status = GARNET_UMQ_ERR_BUSY;
            return kUmqKrBusy;
        }
        sb.refCount++;
        procCtxVa = sb.procCtx.gpu_va;
        procCtxRefHeld = true;
    } else {
        needProcCtxAlloc = true;
    }
    syncActiveCountLocked();
    qid       = table_.slots[gslot].queue_id;
    pageIdx   = table_.slots[gslot].page_idx;
    inPageOff = table_.slots[gslot].doorbell_in_page_offset;
    dbDw      = table_.slots[gslot].doorbell_dword_offset;
    dbByte    = table_.slots[gslot].doorbell_byte_offset;
    IOLockUnlock(lock_);

    auto rollbackSlotAndProcCtx = [&](bool retainProc) {
        VRAMAllocation procToFree {};
        bool doRetain = retainProc;
        IOLockLock(lock_);
        if (retainProc) {
            garnet_umq_tombstone_slot(&table_, gslot);
            if (sessionSlot < GARNET_UMQ_MAX_SESSIONS) {
                leakedSessionToken_[sessionSlot] = sessionToken;
            }
        }
        if (table_.slots[gslot].active && table_.slots[gslot].queue_id == qid) {
            garnet_umq_release_slot(&table_, gslot);
            syncActiveCountLocked();
        }
        if (procCtxRefHeld) {
            releaseSessionProcCtxLocked(sessionSlot, retainProc, &procToFree, &doRetain);
            procCtxRefHeld = false;
        }
        IOLockUnlock(lock_);
        freeVram(gmc, procToFree, doRetain);
    };

    // Allocate per-queue 8 KiB VRAM backing (MQD + gang_ctx) outside manager lock.
    UmqQueueBacking qb {};
    if (!allocVramZeroed(dev, gmc, kQueueVramBytes, &qb.mqdGang)) {
        rollbackSlotAndProcCtx(/*retainProc=*/false);
        out->status = GARNET_UMQ_ERR_NO_MEMORY;
        return kIOReturnNoMemory;
    }
    qb.allocated  = true;
    qb.mqdBar0Off = (qb.mqdGang.gpu_va >= gmc.vram_start)
                        ? (qb.mqdGang.gpu_va - gmc.vram_start)
                        : 0ull;

    // Allocate shared 4 KiB session process_context_addr on first queue (race-safe).
    if (needProcCtxAlloc) {
        VRAMAllocation tmpProc {};
        if (!allocVramZeroed(dev, gmc, kProcCtxVramBytes, &tmpProc)) {
            freeVram(gmc, qb.mqdGang, /*retain=*/false);
            rollbackSlotAndProcCtx(/*retainProc=*/false);
            out->status = GARNET_UMQ_ERR_NO_MEMORY;
            return kIOReturnNoMemory;
        }
        bool freeUnusedTmp = false;
        bool aborted = false;
        bool quiesced = false;
        IOLockLock(lock_);
        if (!table_.slots[gslot].active || table_.slots[gslot].queue_id != qid ||
            table_.quarantined || table_.s3_quiesced) {
            aborted = true;
            quiesced = !table_.quarantined && table_.s3_quiesced;
        } else if (sessionBacking_[sessionSlot].allocated) {
            if (sessionBacking_[sessionSlot].sessionToken == sessionToken) {
                sessionBacking_[sessionSlot].refCount++;
                procCtxVa = sessionBacking_[sessionSlot].procCtx.gpu_va;
                procCtxRefHeld = true;
                freeUnusedTmp = true;
            } else {
                aborted = true;
            }
        } else {
            sessionBacking_[sessionSlot].procCtx         = tmpProc;
            sessionBacking_[sessionSlot].sessionToken    = sessionToken;
            sessionBacking_[sessionSlot].refCount        = 1u;
            sessionBacking_[sessionSlot].allocated       = true;
            sessionBacking_[sessionSlot].retainOnRelease = false;
            procCtxVa = tmpProc.gpu_va;
            procCtxRefHeld = true;
        }
        IOLockUnlock(lock_);
        if (aborted) {
            freeVram(gmc, tmpProc, /*retain=*/false);
            freeVram(gmc, qb.mqdGang, /*retain=*/false);
            rollbackSlotAndProcCtx(/*retainProc=*/false);
            out->status = quiesced ? GARNET_UMQ_ERR_NOT_READY : GARNET_UMQ_ERR_ABORTED;
            return quiesced ? kIOReturnNotReady : kUmqKrAborted;
        }
        if (freeUnusedTmp) {
            freeVram(gmc, tmpProc, /*retain=*/false);
        }
    }

    // Map pinned sysmem wptr and rptr pages into dedicated VMID-0 GART slots for MES 12.1.
    const kern_return_t gartKr = mapQueueGartPages(
        gslot, ctrl.wptrPhysPage, ctrl.rptrPhysPage, &qb.wptrGartPageMc, &qb.rptrGartPageMc);
    if (gartKr != kIOReturnSuccess) {
        freeVram(gmc, qb.mqdGang, /*retain=*/false);
        rollbackSlotAndProcCtx(/*retainProc=*/false);
        out->status = static_cast<uint32_t>(gartKr);
        return gartKr;
    }
    qb.wptrPhysPage = ctrl.wptrPhysPage;
    qb.wptrPageOff  = ctrl.wptrPageOff;
    qb.rptrPhysPage = ctrl.rptrPhysPage;
    qb.rptrPageOff  = ctrl.rptrPageOff;
    qb.gartMapped   = true;
    qb.rptrCpu      = ctrl.rptrCpu;
    qb.wptrCpu      = ctrl.wptrCpu;

    const uint64_t mqdVa      = qb.mqdGang.gpu_va;
    const uint64_t gangCtxVa  = mqdVa + GARNET_UMQ_PAGE_BYTES;
    const uint64_t wptrGartMc = qb.wptrGartPageMc + ctrl.wptrPageOff;
    const uint64_t rptrGartMc = qb.rptrGartPageMc + ctrl.rptrPageOff;

    const uint16_t mesPasid =
        (processId != 0u && processId <= 0xFFFFu)
            ? static_cast<uint16_t>(processId)
            : garnet_umq_session_pasid(sessionSlot, static_cast<uint32_t>(sessionToken & 0xFFFFFFFFull));

    // Populate the GFX12 GFX/Compute MQD page in VRAM and publish PASID before MES_ADD_QUEUE
    // so an immediate UTCL2 fault on the newly mapped queue resolves back to this session.
    IOLockLock(lock_);
    if (!table_.slots[gslot].active || table_.slots[gslot].queue_id != qid ||
        table_.quarantined || table_.s3_quiesced) {
        const bool quiesced = !table_.quarantined && table_.s3_quiesced;
        IOLockUnlock(lock_);
        unmapQueueGartPages(qb.wptrGartPageMc, qb.rptrGartPageMc, /*retain=*/false);
        freeVram(gmc, qb.mqdGang, /*retain=*/false);
        rollbackSlotAndProcCtx(/*retainProc=*/false);
        out->status = quiesced ? GARNET_UMQ_ERR_NOT_READY : GARNET_UMQ_ERR_ABORTED;
        return quiesced ? kIOReturnNotReady : kUmqKrAborted;
    }
    table_.slots[gslot].process_id = mesPasid;
    if (sessionSlot < GARNET_UMQ_MAX_SESSIONS && evictedPasid_[sessionSlot] != 0u) {
        evictedPasid_[sessionSlot] = 0u;
    }
    populateMqdVramLocked(dev, gmc, table_.slots[gslot], qb);
    IOLockUnlock(lock_);

    MESAddQueueInput mesIn {};
    mesIn.process_id                 = mesPasid;
    mesIn.mqd_addr                   = mqdVa;
    mesIn.wptr_addr                  = wptrGartMc; // VMID-0 GART MC (never user-VMID VA)
    mesIn.doorbell_offset            = dbDw;
    mesIn.queue_type                 = mes_queue_type_for(in.queue_type);
    mesIn.pipe_id                    = 0u;
    mesIn.queue_id                   = 0u;
    mesIn.inprocess_gang_priority    = 0u;
    mesIn.gang_global_priority_level = 2u; // Normal
    mesIn.gang_context_addr          = gangCtxVa;
    mesIn.process_context_addr       = procCtxVa;
    // MES firmware writes page_table_base_addr directly into GCVM CONTEXTn_PAGE_TABLE_BASE_ADDR.
    mesIn.page_table_base_addr       = rootPa | PTEFlags::VALID;
    mesIn.flags                      = 0u; // Native UMQ (NOT map_legacy_kq)
    mesIn.process_va_start           = 0ull;
    mesIn.process_va_end             = GARNET_UMQ_PROCESS_VA_END_PFN;
    mesIn.process_quantum            = GARNET_UMQ_PROCESS_QUANTUM_US;
    mesIn.gang_quantum               = GARNET_UMQ_GANG_QUANTUM_US;
    mesIn.vm_context_cntl            = GARNET_UMQ_VM_CONTEXT_CNTL;
    mesIn.trap_en                    = sqTrapEnabled_;
    mesIn.trap_handler_addr          = sqTrapEnabled_ ? sqTrapHandlerVa_ : 0ull;

    // Bracket only the MES_ADD_QUEUE control-plane RPC (and any concurrent-abort
    // MES_REMOVE_QUEUE rollback) with a scoped GFXOFF guard so idle mapped UMQs
    // release GFXOFF refcount back to 0 and let GFX12 enter GFXOFF cleanly.
    kern_return_t mkr = kIOReturnSuccess;
    bool gfxGuardFailed = false;
    bool aborted = false;
    bool quiesced = false;
    bool keepDma = false;
    {
        ScopedUmqGfxOff gfxGuard(hwOps_, dev);
        if (!gfxGuard.ok()) {
            gfxGuardFailed = true;
            mkr = gfxGuard.status;
        } else {
            const bool ownsGfxOff = gfxGuard.kernelOwnsGfxOff();
            mkr = callAddQueue(dev, mes, mesIn, ownsGfxOff);
            if (mkr == kIOReturnSuccess) {
                sysmem_rmb();
                qb.lastObservedWptr       = *ctrl.wptrCpu;
                qb.lastObservedGfxOffWptr = qb.lastObservedWptr;

                IOLockLock(lock_);
                if (!table_.slots[gslot].active || table_.slots[gslot].queue_id != qid ||
                    table_.quarantined || table_.s3_quiesced) {
                    aborted  = true;
                    quiesced = !table_.quarantined && table_.s3_quiesced;
                    IOLockUnlock(lock_);
                    keepDma = (callRemoveQueue(dev, mes, mesIn.queue_type, dbDw, gangCtxVa,
                                               0u, ownsGfxOff) != kIOReturnSuccess);
                } else {
                    table_.slots[gslot].hw_mapped       = true;
                    table_.slots[gslot].wptr_gart_mc    = wptrGartMc;
                    table_.slots[gslot].rptr_gart_mc    = rptrGartMc;
                    table_.slots[gslot].mqd_gpu_va      = mqdVa;
                    table_.slots[gslot].proc_ctx_gpu_va = procCtxVa;
                    table_.slots[gslot].gang_ctx_gpu_va = gangCtxVa;
                    queueBacking_[gslot]                = qb;
                    savedMesIn_[gslot]                  = mesIn;
                    IOLockUnlock(lock_);
                }
            }
        }
    }
    if (mkr != kIOReturnSuccess) {
        const bool maybeMapped = !gfxGuardFailed && add_queue_unconfirmed(mkr);
        unmapQueueGartPages(qb.wptrGartPageMc, qb.rptrGartPageMc, maybeMapped);
        freeVram(gmc, qb.mqdGang, maybeMapped);
        rollbackSlotAndProcCtx(maybeMapped);
        out->status = gfxGuardFailed ? GARNET_UMQ_ERR_ABORTED : static_cast<uint32_t>(mkr);
        return mkr;
    }
    if (aborted) {
        unmapQueueGartPages(qb.wptrGartPageMc, qb.rptrGartPageMc, keepDma);
        freeVram(gmc, qb.mqdGang, keepDma);
        rollbackSlotAndProcCtx(keepDma);
        out->status = quiesced ? GARNET_UMQ_ERR_NOT_READY : GARNET_UMQ_ERR_ABORTED;
        return quiesced ? kIOReturnNotReady : kUmqKrAborted;
    }

    out->queue_id                  = qid;
    out->status                    = GARNET_UMQ_OK;
    out->doorbell_page_index       = pageIdx;
    out->doorbell_dword_offset     = dbDw;
    out->doorbell_bar2_byte_offset = dbByte;
    out->doorbell_in_page_offset   = inPageOff;
    out->map_handle                = RDNA4N_MEM_UMQ_DOORBELL_PAGE;
    return kIOReturnSuccess;
}

kern_return_t MesUmqManager::drainAndUnmapQueue(const DeviceContext &dev,
                                                MESContext &mes,
                                                uint32_t qType,
                                                uint32_t dbOff,
                                                uint64_t gangCtx,
                                                uint32_t ringSizeBytes,
                                                const UmqQueueBacking &qb,
                                                bool resetBeforeRemove) {
    bool drained = true;
    if (!resetBeforeRemove && qb.rptrCpu && qb.wptrCpu && ringSizeBytes >= GARNET_UMQ_MIN_RING_BYTES) {
        drained = false;
        uint64_t lastW = qb.lastObservedWptr;
#ifdef KERNEL
        constexpr uint32_t kFastIters  = 100u; // 2 ms @ 20 us
        constexpr uint32_t kTotalIters = 198u; // + 98 ms @ 1 ms = 100 ms cap
#else
        constexpr uint32_t kFastIters  = 2u;
        constexpr uint32_t kTotalIters = 2u;
#endif
        for (uint32_t iter = 0u; iter < kTotalIters; ++iter) {
            if (dev.graphicsPowerQuarantined()) break;
            sysmem_rmb();
            const uint32_t rptr = *qb.rptrCpu;
            const uint64_t wptr = *qb.wptrCpu;
            bool moved = false;
            if (!garnet_umq_ring_busy(rptr, wptr, ringSizeBytes, lastW, &moved)) {
                drained = true;
                break;
            }
            if (moved) lastW = wptr;
#ifdef KERNEL
            if (iter < kFastIters) IODelay(20);
            else                   IOSleep(1);
#else
            (void)kFastIters;
#endif
        }
    }

    ScopedUmqGfxOff gfxGuard(hwOps_, dev);
    if (!gfxGuard.ok()) return gfxGuard.status;
    const bool ownsGfxOff = gfxGuard.kernelOwnsGfxOff();

    const bool removeFirst = !resetBeforeRemove && drained;
    if (removeFirst) {
        if (callRemoveQueue(dev, mes, qType, dbOff, gangCtx, 0u, ownsGfxOff) == kIOReturnSuccess) {
            return kIOReturnSuccess;
        }
    }
    const kern_return_t resetKr = callResetQueue(dev, mes, qType, dbOff, gangCtx, ownsGfxOff);
    // kIOReturnError: the firmware answered and refused, as it does for a queue it does not hold to be hung.
    // No retry after a timeout.
    if (resetKr != kIOReturnSuccess && (resetKr != kIOReturnError || removeFirst)) return resetKr;
    // Without remove_after_reset: that is for a queue on the firmware's own hung list. After a reset by
    // doorbell the firmware refused it, then faulted at address 0 and refused every later remove.
    return callRemoveQueue(dev, mes, qType, dbOff, gangCtx, 0u, ownsGfxOff);
}

kern_return_t MesUmqManager::destroyQueue(const DeviceContext &dev,
                                          GMCContext &gmc,
                                          MESContext &mes,
                                          uint64_t sessionToken,
                                          uint32_t queueId) {
    if (!inited_ || !lock_ || !opLock_) return kIOReturnNotReady;
    ScopedUmqLock opGuard(opLock_);
    if (!inited_ || !lock_) return kIOReturnNotReady;

    IOLockLock(lock_);
    const uint32_t gslot = garnet_umq_find_by_id(&table_, sessionToken, queueId);
    if (gslot == GARNET_UMQ_SLOT_NONE) {
        IOLockUnlock(lock_);
        return kIOReturnNotFound;
    }
    const uint32_t sessSlot  = table_.slots[gslot].session_slot;
    const uint16_t slotPasid = table_.slots[gslot].process_id;
    const uint32_t qType     = mes_queue_type_for(table_.slots[gslot].queue_type);
    const uint32_t dbOff     = table_.slots[gslot].doorbell_dword_offset;
    const uint64_t gangCtx   = table_.slots[gslot].gang_ctx_gpu_va;
    const uint32_t ringBytes = table_.slots[gslot].ring_size_bytes;
    const bool wasMapped     = table_.slots[gslot].hw_mapped;
    const bool hung          = table_.quarantined;
    UmqQueueBacking qb       = queueBacking_[gslot];
    table_.slots[gslot].hw_mapped = false;
    queueBacking_[gslot]    = UmqQueueBacking{};
    savedMesIn_[gslot]      = MESAddQueueInput{};
    IOLockUnlock(lock_);

    bool keepDma = hung;
    kern_return_t rkr = kIOReturnSuccess;
    if (wasMapped && !hung) {
        rkr = drainAndUnmapQueue(dev, mes, qType, dbOff, gangCtx, ringBytes, qb,
                                 /*resetBeforeRemove=*/false);
        if (rkr != kIOReturnSuccess) keepDma = true;
    }
    if (qb.gartMapped) {
        unmapQueueGartPages(qb.wptrGartPageMc, qb.rptrGartPageMc, keepDma);
    }
    if (qb.allocated) {
        freeVram(gmc, qb.mqdGang, keepDma);
    }
    free_saved_mqd(qb.s3SavedMqd);

    VRAMAllocation procToFree {};
    bool retainProc = keepDma;
    IOLockLock(lock_);
    if (keepDma) {
        garnet_umq_tombstone_slot(&table_, gslot);
        if (sessSlot < GARNET_UMQ_MAX_SESSIONS) {
            leakedSessionToken_[sessSlot] = sessionToken;
        }
    }
    garnet_umq_release_slot(&table_, gslot);
    if (!keepDma && wasMapped && slotPasid != 0u && sessSlot < GARNET_UMQ_MAX_SESSIONS &&
        garnet_umq_session_active_count(&table_, sessionToken) == 0u) {
        evictedPasid_[sessSlot] = slotPasid;
    }
    syncActiveCountLocked();
    releaseSessionProcCtxLocked(sessSlot, keepDma, &procToFree, &retainProc);
    IOLockUnlock(lock_);
    freeVram(gmc, procToFree, retainProc);
    return rkr;
}

kern_return_t MesUmqManager::lookupSessionDoorbellPage(uint64_t sessionToken,
                                                       uint64_t *outBar2ByteOffset,
                                                       uint64_t *outBytes) const {
    if (!outBar2ByteOffset || !outBytes) return kIOReturnBadArgument;
    *outBar2ByteOffset = 0ull;
    *outBytes          = 0ull;
    if (!inited_ || !lock_) return kIOReturnNotReady;

    IOLockLock(lock_);
    if (table_.quarantined) {
        IOLockUnlock(lock_);
        return kUmqKrAborted;
    }
    if (table_.s3_quiesced) {
        IOLockUnlock(lock_);
        return kIOReturnNotReady;
    }
    const uint32_t gslot = garnet_umq_find_mapped_by_session(&table_, sessionToken);
    if (gslot == GARNET_UMQ_SLOT_NONE) {
        IOLockUnlock(lock_);
        return kUmqKrNotPermitted;
    }
    const uint64_t byteOff = table_.slots[gslot].doorbell_byte_offset;
    const uint64_t b2Size  = table_.bar2_size;
    IOLockUnlock(lock_);

    if (!garnet_umq_bar2_subrange_safe(byteOff, GARNET_UMQ_PAGE_BYTES, b2Size)) {
        return kUmqKrNotPermitted;
    }
    *outBar2ByteOffset = byteOff;
    *outBytes          = GARNET_UMQ_PAGE_BYTES;
    return kIOReturnSuccess;
}

bool MesUmqManager::releaseSession(const DeviceContext &dev,
                                   GMCContext &gmc,
                                   MESContext &mes,
                                   uint64_t sessionToken,
                                   bool forceLeak,
                                   bool preserveLeakRecord,
                                   bool resetBeforeRemove) {
    if (!inited_ || !lock_ || !opLock_ || sessionToken == 0ull) return true;
    ScopedUmqLock opGuard(opLock_);
    if (!inited_ || !lock_) return true;

    bool allClean = true;
    for (;;) {
        IOLockLock(lock_);
        const uint32_t gslot = garnet_umq_find_by_session(&table_, sessionToken);
        if (gslot == GARNET_UMQ_SLOT_NONE) {
            IOLockUnlock(lock_);
            break;
        }
        const uint32_t sessSlot  = table_.slots[gslot].session_slot;
        const uint16_t slotPasid = table_.slots[gslot].process_id;
        const uint32_t qType     = mes_queue_type_for(table_.slots[gslot].queue_type);
        const uint32_t dbOff     = table_.slots[gslot].doorbell_dword_offset;
        const uint64_t gangCtx   = table_.slots[gslot].gang_ctx_gpu_va;
        const uint32_t ringBytes = table_.slots[gslot].ring_size_bytes;
        const bool wasMapped     = table_.slots[gslot].hw_mapped;
        const bool hung          = table_.quarantined || forceLeak;
        UmqQueueBacking qb       = queueBacking_[gslot];
        table_.slots[gslot].hw_mapped = false;
        queueBacking_[gslot]    = UmqQueueBacking{};
        savedMesIn_[gslot]      = MESAddQueueInput{};
        IOLockUnlock(lock_);

        bool keepDma = hung;
        if (wasMapped && !hung) {
            if (drainAndUnmapQueue(dev, mes, qType, dbOff, gangCtx, ringBytes, qb,
                                   resetBeforeRemove) != kIOReturnSuccess) {
                keepDma = true;
            }
        }
        if (qb.gartMapped) {
            unmapQueueGartPages(qb.wptrGartPageMc, qb.rptrGartPageMc, keepDma);
        }
        if (qb.allocated) {
            freeVram(gmc, qb.mqdGang, keepDma);
        }
        free_saved_mqd(qb.s3SavedMqd);
        if (keepDma) allClean = false;

        VRAMAllocation procToFree {};
        bool retainProc = keepDma;
        IOLockLock(lock_);
        if (keepDma) {
            garnet_umq_tombstone_slot(&table_, gslot);
            if (preserveLeakRecord && sessSlot < GARNET_UMQ_MAX_SESSIONS) {
                leakedSessionToken_[sessSlot] = sessionToken;
            }
        } else if (wasMapped && slotPasid != 0u && sessSlot < GARNET_UMQ_MAX_SESSIONS) {
            evictedPasid_[sessSlot] = slotPasid;
        }
        garnet_umq_release_slot(&table_, gslot);
        syncActiveCountLocked();
        releaseSessionProcCtxLocked(sessSlot, keepDma, &procToFree, &retainProc);
        IOLockUnlock(lock_);
        freeVram(gmc, procToFree, retainProc);
    }
    IOLockLock(lock_);
    for (uint32_t s = 0u; s < GARNET_UMQ_MAX_SESSIONS; ++s) {
        if (leakedSessionToken_[s] == sessionToken) {
            if (!preserveLeakRecord) {
                leakedSessionToken_[s] = 0ull;
            }
            allClean = false;
        }
    }
    IOLockUnlock(lock_);
    return allClean;
}

void MesUmqManager::s3Quiesce(const DeviceContext &dev, MESContext &mes) {
    if (!inited_ || !lock_ || !opLock_) return;
    ScopedUmqLock opGuard(opLock_);
    if (!inited_ || !lock_) return;

    uint32_t unmapped = 0u, failed = 0u, savedCount = 0u;
    IOLockLock(lock_);
    table_.s3_quiesced = true;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        if (!table_.slots[i].active || !table_.slots[i].hw_mapped) continue;
        const uint32_t qid       = table_.slots[i].queue_id;
        const uint32_t abiType   = table_.slots[i].queue_type;
        const uint32_t qType     = mes_queue_type_for(abiType);
        const uint32_t dbOff     = table_.slots[i].doorbell_dword_offset;
        const uint64_t gangCtx   = table_.slots[i].gang_ctx_gpu_va;
        const uint32_t ringBytes = table_.slots[i].ring_size_bytes;
        const UmqQueueBacking qb = queueBacking_[i];
        uint32_t *oldSaved       = queueBacking_[i].s3SavedMqd;
        queueBacking_[i].s3SavedMqd = nullptr;
        table_.slots[i].hw_mapped = false;
        IOLockUnlock(lock_);

        free_saved_mqd(oldSaved);
        const kern_return_t ukr = drainAndUnmapQueue(
            dev, mes, qType, dbOff, gangCtx, ringBytes, qb, /*resetBeforeRemove=*/false);
        uint64_t quiescedWptr = qb.lastObservedWptr;
        if (qb.wptrCpu) {
            sysmem_rmb();
            quiescedWptr = *qb.wptrCpu;
        }
        uint32_t *savedMqd = nullptr;
        if (ukr == kIOReturnSuccess) {
            ++unmapped;
            // On real MES hardware, MES_REMOVE_QUEUE writes the live HQD registers back to
            // the 4 KiB MQD page in VRAM. Snapshot it into host RAM so s3Resume can restore
            // the exact hardware MQD state verbatim (matching Linux amdgpu_userq).
            if (!hwOps_.removeQueue && qb.allocated && dev.bar0 &&
                qb.mqdGang.size >= kQueueVramBytes &&
                bar0_range_ok(dev, qb.mqdBar0Off, GARNET_UMQ_PAGE_BYTES)) {
                amdgpu_hdp_invalidate(dev);
                savedMqd = alloc_saved_mqd();
                if (savedMqd) {
                    for (uint32_t dw = 0u; dw < GARNET_UMQ_PAGE_DWORDS; ++dw) {
                        savedMqd[dw] = RBAR0_32(dev, qb.mqdBar0Off + static_cast<uint64_t>(dw) * 4ull);
                    }
                    if (garnet_umq_saved_mqd_valid(savedMqd, qb.mqdGang.gpu_va)) {
                        ++savedCount;
                        if (abiType == RDNA4N_UMQ_TYPE_COMPUTE) {
                            AMDGPU_LOG("umq", "s3Quiesce slot=%u compute saved MQD active=%u rptr=0x%x wptr=0x%x:%08x hostW=0x%llx",
                                       i, savedMqd[130], savedMqd[138], savedMqd[183], savedMqd[182],
                                       static_cast<unsigned long long>(quiescedWptr));
                        } else {
                            AMDGPU_LOG("umq", "s3Quiesce slot=%u gfx saved MQD active=%u rptr=0x%x off=0x%x csmd=0x%x wptr=0x%x:%08x hostW=0x%llx",
                                       i, savedMqd[130], savedMqd[138], savedMqd[144], savedMqd[148],
                                       savedMqd[150], savedMqd[149],
                                       static_cast<unsigned long long>(quiescedWptr));
                        }
                    } else {
                        free_saved_mqd(savedMqd);
                    }
                }
            }
        } else {
            ++failed;
        }

        IOLockLock(lock_);
        if (table_.slots[i].active && table_.slots[i].queue_id == qid) {
            queueBacking_[i].s3QuiescedWptr = quiescedWptr;
            queueBacking_[i].s3SavedMqd     = savedMqd;
            queueBacking_[i].unmapUnconfirmed = (ukr != kIOReturnSuccess);
            savedMqd = nullptr;
        }
        IOLockUnlock(lock_);
        free_saved_mqd(savedMqd);
        IOLockLock(lock_);
    }
    IOLockUnlock(lock_);
    if (unmapped != 0u || failed != 0u) {
        AMDGPU_LOG("umq", "s3Quiesce done unmapped=%u failed=%u savedMqd=%u", unmapped, failed, savedCount);
    }
}

void MesUmqManager::s3Resume(const DeviceContext &dev, GMCContext &gmc, MESContext &mes) {
    if (!inited_ || !lock_ || !opLock_) return;
    ScopedUmqLock opGuard(opLock_);
    if (!inited_ || !lock_) return;

    uint32_t mapped = 0u, failed = 0u, fromSaved = 0u;
    IOLockLock(lock_);
    if (table_.quarantined) {
        IOLockUnlock(lock_);
        return;
    }

    // Keep table_.s3_quiesced = true across the entire resume loop so no reader or
    // concurrent caller observes half-restored state until every queue finishes resuming.
    for (uint32_t s = 0u; s < GARNET_UMQ_MAX_SESSIONS; ++s) {
        if (!sessionBacking_[s].allocated || sessionBacking_[s].retainOnRelease) continue;
        zeroVramRange(dev, gmc, sessionBacking_[s].procCtx, kProcCtxVramBytes);
    }

    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        if (!table_.slots[i].active || table_.slots[i].hw_mapped) continue;
        const uint32_t qid       = table_.slots[i].queue_id;
        const uint32_t abiType   = table_.slots[i].queue_type;
        const uint32_t ringBytes = table_.slots[i].ring_size_bytes;
        const uint32_t sessSlot  = table_.slots[i].session_slot;
        const uint64_t sessTok   = table_.slots[i].session_token;
        const uint64_t dbByte    = table_.slots[i].doorbell_byte_offset;
        const MESAddQueueInput mesIn = savedMesIn_[i];
        const UmqQueueBacking qbSnap = queueBacking_[i];
        uint32_t *savedMqd = queueBacking_[i].s3SavedMqd;
        queueBacking_[i].s3SavedMqd = nullptr;
        bool usedSavedMqd = false;
        if (qbSnap.allocated && qbSnap.mqdGang.size >= kQueueVramBytes) {
            VRAMAllocation gangOnly = qbSnap.mqdGang;
            gangOnly.gpu_va += GARNET_UMQ_PAGE_BYTES;
            gangOnly.size   -= GARNET_UMQ_PAGE_BYTES;
            zeroVramRange(dev, gmc, gangOnly, GARNET_UMQ_PAGE_BYTES);
            const uint64_t off = (qbSnap.mqdGang.gpu_va >= gmc.vram_start)
                                     ? (qbSnap.mqdGang.gpu_va - gmc.vram_start)
                                     : 0ull;
            if (savedMqd && garnet_umq_saved_mqd_valid(savedMqd, qbSnap.mqdGang.gpu_va) &&
                dev.bar0 && bar0_range_ok(dev, off, GARNET_UMQ_PAGE_BYTES)) {
                garnet_umq_sanitize_saved_mqd(savedMqd, abiType);
                bar0_memcpy_to_vram(dev, off, savedMqd, GARNET_UMQ_PAGE_BYTES);
                storeFence();
                (void)gmc_hdp_flush(dev);
                usedSavedMqd = true;
                ++fromSaved;
            } else {
                uint64_t quiescentPtr = qbSnap.lastObservedWptr;
                if (qbSnap.wptrCpu) {
                    sysmem_rmb();
                    quiescentPtr = *qbSnap.wptrCpu;
                }
                populateMqdVramLocked(dev, gmc, table_.slots[i], qbSnap, quiescentPtr);
            }
        }
        IOLockUnlock(lock_);
        free_saved_mqd(savedMqd);

        uint64_t remapWptrMc = 0ull, remapRptrMc = 0ull;
        kern_return_t mkr = mapQueueGartPages(
            i, qbSnap.wptrPhysPage, qbSnap.rptrPhysPage, &remapWptrMc, &remapRptrMc);
        bool maybeMapped = qbSnap.unmapUnconfirmed;
        if (mkr == kIOReturnSuccess) {
            ScopedUmqGfxOff gfxGuard(hwOps_, dev);
            mkr = gfxGuard.status;
            if (gfxGuard.ok()) {
                mkr = callAddQueue(dev, mes, mesIn, gfxGuard.kernelOwnsGfxOff());
                maybeMapped = maybeMapped || mkr == kIOReturnSuccess || add_queue_unconfirmed(mkr);
            }
        }
        if (mkr == kIOReturnSuccess && usedSavedMqd && !hwOps_.addQueue && qbSnap.wptrCpu) {
            sysmem_rmb();
            const uint64_t curWptr = *qbSnap.wptrCpu;
            const uint32_t curRptr = qbSnap.rptrCpu ? *qbSnap.rptrCpu : static_cast<uint32_t>(curWptr);
            if (garnet_umq_s3_needs_doorbell(curWptr, qbSnap.s3QuiescedWptr, curRptr, ringBytes)) {
                WDOORBELL64(dev, dbByte, curWptr);
            }
        }

        IOLockLock(lock_);
        if (mkr == kIOReturnSuccess && !table_.quarantined &&
            table_.slots[i].active && table_.slots[i].queue_id == qid) {
            table_.slots[i].hw_mapped       = true;
            queueBacking_[i].wptrGartPageMc = remapWptrMc;
            queueBacking_[i].rptrGartPageMc = remapRptrMc;
            queueBacking_[i].gartMapped     = true;
            queueBacking_[i].unmapUnconfirmed = false;
            ++mapped;
            if (queueBacking_[i].wptrCpu) {
                sysmem_rmb();
                queueBacking_[i].lastObservedWptr       = *queueBacking_[i].wptrCpu;
                queueBacking_[i].lastObservedGfxOffWptr = queueBacking_[i].lastObservedWptr;
            }
        } else {
            ++failed;
            // Re-add failed (or quarantined mid-resume): release slot; tombstone & retain DMA if MES mapped it
            // or may still do so.
            const bool keepDma = maybeMapped;
            UmqQueueBacking qb = queueBacking_[i];
            queueBacking_[i]   = UmqQueueBacking{};
            savedMesIn_[i]     = MESAddQueueInput{};
            if (keepDma) {
                garnet_umq_tombstone_slot(&table_, i);
                if (sessSlot < GARNET_UMQ_MAX_SESSIONS) {
                    leakedSessionToken_[sessSlot] = sessTok;
                }
            }
            garnet_umq_release_slot(&table_, i);
            syncActiveCountLocked();
            VRAMAllocation procToFree {};
            bool retainProc = keepDma;
            releaseSessionProcCtxLocked(sessSlot, keepDma, &procToFree, &retainProc);
            IOLockUnlock(lock_);
            if (qb.gartMapped || remapWptrMc != 0ull || remapRptrMc != 0ull) {
                const uint64_t umW = remapWptrMc ? remapWptrMc : qb.wptrGartPageMc;
                const uint64_t umR = remapRptrMc ? remapRptrMc : qb.rptrGartPageMc;
                unmapQueueGartPages(umW, umR, keepDma);
            }
            if (qb.allocated) {
                freeVram(gmc, qb.mqdGang, keepDma);
            }
            free_saved_mqd(qb.s3SavedMqd);
            freeVram(gmc, procToFree, retainProc);
            IOLockLock(lock_);
        }
    }
    if (!table_.quarantined) {
        table_.s3_quiesced = false;
    }
    IOLockUnlock(lock_);
    if (mapped != 0u || failed != 0u) {
        AMDGPU_LOG("umq", "s3Resume done mapped=%u failed=%u fromSavedMqd=%u", mapped, failed, fromSaved);
    }
}

void MesUmqManager::quarantineOnHang() {
    if (!inited_ || !lock_) return;
    IOLockLock(lock_);
    table_.quarantined = true;
    IOLockUnlock(lock_);
}

void MesUmqManager::snapshotQueues(uint32_t startIndex, RDNA4UmqSnapshot *out) const {
    if (!out) return;
    *out = RDNA4UmqSnapshot{};
    out->abi_version      = RDNA4_UMQ_SNAPSHOT_ABI_VERSION;
    out->start_index      = startIndex;
    out->next_start_index = RDNA4_UMQ_SNAPSHOT_END;
    out->gang_quantum_us  = static_cast<uint32_t>(GARNET_UMQ_GANG_QUANTUM_US);

    if (!inited_ || !lock_) return;

    IOLockLock(lock_);
    if (!table_.quarantined && !table_.s3_quiesced && table_.max_pages > 0u) {
        out->flags |= RDNA4_UMQ_SNAP_FLAG_READY;
    }
    if (table_.quarantined) {
        out->flags |= RDNA4_UMQ_SNAP_FLAG_QUARANTINED;
    }
    if (table_.s3_quiesced) {
        out->flags |= RDNA4_UMQ_SNAP_FLAG_S3_QUIESCED;
    }

    sysmem_rmb();
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        const GarnetUmqEntry &e  = table_.slots[i];
        const UmqQueueBacking &b = queueBacking_[i];
        const uint32_t sessSlot  = e.active ? e.session_slot : (i / GARNET_UMQ_MAX_QUEUES_PER_SESSION);
        const bool slotTomb      = table_.slot_tombstoned[i];
        const bool sessTomb      = (sessSlot < GARNET_UMQ_MAX_SESSIONS) &&
                                   __atomic_load_n(&table_.session_tombstoned[sessSlot], __ATOMIC_ACQUIRE);

        if (e.active) {
            out->total_active++;
            if (e.hw_mapped) {
                if (e.queue_type == RDNA4N_UMQ_TYPE_COMPUTE) {
                    out->total_compute_mapped++;
                } else if (e.queue_type == RDNA4N_UMQ_TYPE_GFX) {
                    out->total_gfx_mapped++;
                }
            }
        }
        if (slotTomb) {
            out->total_tombstoned++;
        }
        if (b.unmapUnconfirmed) {
            out->total_unmap_unconfirmed++;
        }

        const bool include = e.active || slotTomb || b.unmapUnconfirmed;
        if (!include || i < startIndex) {
            continue;
        }
        if (out->entry_count >= RDNA4_UMQ_SNAPSHOT_MAX_ENTRIES) {
            if (out->next_start_index == RDNA4_UMQ_SNAPSHOT_END) {
                out->next_start_index = i;
            }
            continue;
        }

        RDNA4UmqQueueInfo &q = out->entries[out->entry_count++];
        q.slot_index            = i;
        q.session_slot          = sessSlot;
        q.queue_id              = e.active ? e.queue_id : 0u;
        q.queue_type            = e.active ? e.queue_type : 0u;
        q.pid                   = -1;
        q.doorbell_dword_offset = e.active ? e.doorbell_dword_offset : 0u;
        q.ring_size_bytes       = e.active ? e.ring_size_bytes : 0u;

        uint32_t qflags = 0u;
        if (e.active)                     qflags |= RDNA4_UMQ_QFLAG_ACTIVE;
        if (e.active && e.hw_mapped)      qflags |= RDNA4_UMQ_QFLAG_HW_MAPPED;
        if (slotTomb || sessTomb)         qflags |= RDNA4_UMQ_QFLAG_TOMBSTONED;
        if (b.unmapUnconfirmed)           qflags |= RDNA4_UMQ_QFLAG_UNMAP_UNCONFIRMED;
        if (b.gartMapped)                 qflags |= RDNA4_UMQ_QFLAG_GART_MAPPED;
        if (table_.s3_quiesced && e.active) qflags |= RDNA4_UMQ_QFLAG_S3_QUIESCED;
        q.flags = qflags;

        q.rptr                       = (e.active && b.rptrCpu) ? static_cast<uint64_t>(*b.rptrCpu) : 0ull;
        q.wptr                       = (e.active && b.wptrCpu) ? *b.wptrCpu : 0ull;
        q.last_observed_wptr         = e.active ? b.lastObservedWptr : 0ull;
        q.last_observed_compute_wptr = e.active ? b.lastObservedComputeWptr : 0ull;
    }
    IOLockUnlock(lock_);
}

} // namespace mes_umq
} // namespace amdgpu
