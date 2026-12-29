// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel implementation of User-Space SDMA Transfer Rings & Cross-Queue Async DMA.

#include "sdma_user_ring.hpp"

#include <string.h>
#include <IOKit/IOLib.h>

#include "amdgpu_log.h"
#include "amdgpu_smu.h"
#include "nbif_v6_3_1.h"

#ifdef KERNEL
#include <kern/thread.h>
#else
#include <pthread.h>
#endif

#define SDMA_UR_LOG(fmt, ...) AMDGPU_LOG("sdma-user", fmt, ##__VA_ARGS__)

namespace amdgpu {
namespace sdma_user {

namespace {

inline uint32_t pack_gc_version(const DeviceContext &dev) {
    const IPVersion gc = dev.ip.getVersion(IPBlock::GC);
    return ((gc.major & 0xFFu) << 16) | ((gc.minor & 0xFFu) << 8) | (gc.rev & 0xFFu);
}

inline uint64_t wb_read64(const void *wbCpu, uint32_t byteOff) {
    if (!wbCpu || byteOff + 8u > GARNET_SDMA_PAGE_BYTES) return 0ull;
    sysmem_rmb();
    return *reinterpret_cast<const volatile uint64_t *>(
        static_cast<const uint8_t *>(wbCpu) + byteOff);
}

inline void wb_write64(void *wbCpu, uint32_t byteOff, uint64_t value) {
    if (!wbCpu || byteOff + 8u > GARNET_SDMA_PAGE_BYTES) return;
    *reinterpret_cast<volatile uint64_t *>(static_cast<uint8_t *>(wbCpu) + byteOff) = value;
    sysmem_wmb();
}

inline uint32_t wb_read32(const void *wbCpu, uint32_t byteOff) {
    if (!wbCpu || byteOff + 4u > GARNET_SDMA_PAGE_BYTES) return 0u;
    sysmem_rmb();
    return *reinterpret_cast<const volatile uint32_t *>(
        static_cast<const uint8_t *>(wbCpu) + byteOff);
}

inline kern_return_t pure_rc_to_kr(uint32_t rc) {
    switch (rc) {
    case GARNET_SDMA_OK:            return kIOReturnSuccess;
    case GARNET_SDMA_ERR_NO_MEMORY: return kIOReturnNoMemory;
    case GARNET_SDMA_ERR_NO_RES:    return kSdmaKrNoResources;
    case GARNET_SDMA_ERR_NO_SPACE:  return kIOReturnNoSpace;
    case GARNET_SDMA_ERR_NOT_PRIV:  return kSdmaKrNotPrivileged;
    case GARNET_SDMA_ERR_BAD_ARG:   return kIOReturnBadArgument;
    case GARNET_SDMA_ERR_UNSUPP:    return kIOReturnUnsupported;
    case GARNET_SDMA_ERR_BUSY:      return kSdmaKrBusy;
    case GARNET_SDMA_ERR_TIMEOUT:   return kIOReturnTimeout;
    case GARNET_SDMA_ERR_NOT_READY: return kIOReturnNotReady;
    case GARNET_SDMA_ERR_NOT_PERM:  return kSdmaKrNotPermitted;
    case GARNET_SDMA_ERR_ABORTED:   return kSdmaKrAborted;
    case GARNET_SDMA_ERR_NOT_FOUND: return kIOReturnNotFound;
    case GARNET_SDMA_ERR_IO:        return kIOReturnIOError;
    default:                        return kIOReturnError;
    }
}

const SdmaUserRingManager *gBoundMgr = nullptr;
const DeviceContext       *gBoundDev = nullptr;

struct ThreadTimelineBatchSlot {
    volatile uintptr_t ownerKey;
    GarnetSdmaTimelineBatch batch;
};

constexpr uint32_t kThreadTimelineBatchSlots = 32u;
static ThreadTimelineBatchSlot gThreadTimelineBatches[kThreadTimelineBatchSlots];

inline uintptr_t currentThreadKey() {
#ifdef KERNEL
    return reinterpret_cast<uintptr_t>(current_thread());
#else
    return reinterpret_cast<uintptr_t>(pthread_self());
#endif
}

inline bool threadBatchTake(GarnetSdmaTimelineBatch *out) {
    if (!out) return false;
    const uintptr_t key = currentThreadKey();
    for (uint32_t i = 0u; i < kThreadTimelineBatchSlots; ++i) {
        ThreadTimelineBatchSlot &slot = gThreadTimelineBatches[i];
        if (__atomic_load_n(&slot.ownerKey, __ATOMIC_ACQUIRE) != key) continue;
        if (__atomic_exchange_n(&slot.ownerKey, 0u, __ATOMIC_ACQ_REL) != key) continue;
        *out = slot.batch;
        slot.batch = GarnetSdmaTimelineBatch{};
        return true;
    }
    return false;
}

// Kernel-owned ring staging write (wraps around power-of-2 ring in BAR0 VRAM).
inline void ring_emit_dwords(const DeviceContext &dev, const SdmaSlotRuntime &rt,
                             uint64_t &wptrDw, const uint32_t *src, uint32_t count) {
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t idx = static_cast<uint32_t>(wptrDw & rt.ring_ptr_mask);
        WBAR0_32(dev, rt.ring_vram_off + static_cast<uint64_t>(idx) * 4ull, src[i]);
        ++wptrDw;
    }
}

} // namespace

void sdma_timeline_set_thread_batch(const GarnetSdmaTimelineBatch &batch) {
    if (!batch.active || batch.num_waits > GARNET_SDMA_TIMELINE_MAX_OPS ||
        batch.num_signals > GARNET_SDMA_TIMELINE_MAX_OPS) {
        return;
    }
    const uintptr_t key = currentThreadKey();
    for (uint32_t i = 0u; i < kThreadTimelineBatchSlots; ++i) {
        ThreadTimelineBatchSlot &slot = gThreadTimelineBatches[i];
        if (__atomic_load_n(&slot.ownerKey, __ATOMIC_ACQUIRE) == key) {
            slot.batch = batch;
            return;
        }
    }
    for (uint32_t i = 0u; i < kThreadTimelineBatchSlots; ++i) {
        ThreadTimelineBatchSlot &slot = gThreadTimelineBatches[i];
        uintptr_t expected = 0u;
        if (__atomic_compare_exchange_n(&slot.ownerKey, &expected, key, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            slot.batch = batch;
            return;
        }
    }
}

void sdma_timeline_clear_thread_batch() {
    const uintptr_t key = currentThreadKey();
    for (uint32_t i = 0u; i < kThreadTimelineBatchSlots; ++i) {
        ThreadTimelineBatchSlot &slot = gThreadTimelineBatches[i];
        if (__atomic_load_n(&slot.ownerKey, __ATOMIC_ACQUIRE) == key) {
            (void)__atomic_exchange_n(&slot.ownerKey, 0u, __ATOMIC_ACQ_REL);
            slot.batch = GarnetSdmaTimelineBatch{};
            return;
        }
    }
}

bool SdmaUserRingManager::enterActiveOp() {
    __atomic_fetch_add(&inFlight_, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&quiescing_, __ATOMIC_SEQ_CST) != 0u) {
        __atomic_fetch_sub(&inFlight_, 1u, __ATOMIC_SEQ_CST);
        return false;
    }
    return true;
}

void SdmaUserRingManager::leaveActiveOp() {
    __atomic_fetch_sub(&inFlight_, 1u, __ATOMIC_SEQ_CST);
}

kern_return_t SdmaUserRingManager::init(DeviceContext &dev, const SDMAContext &sdma) {
    if (!dev.ip.isResolved(IPBlock::GC)) return kIOReturnNotReady;
    if (dev.graphicsPowerQuarantined()) return kSdmaKrAborted;

    if (!lock_) {
        lock_ = IOLockAlloc();
        if (!lock_) return kIOReturnNoMemory;
    }

    uint32_t presentEngines = 0u;
    for (uint32_t i = 0u; i < kSDMAInstanceCount; ++i) {
        if (sdma.instance_present[i] && sdma.instance[i].inited && sdma.instance[i].enabled) {
            ++presentEngines;
        }
    }
    const uint32_t gcVer = pack_gc_version(dev);
    const uint32_t winStart = sdma_nbif_doorbell_range_offset(dev.doorbell.index);
    const uint32_t winSize  = sdma_nbif_doorbell_range_size(dev.doorbell.index);

    IOLockLock(lock_);
    gcVersion_ = gcVer;
    sdmaInstances_ = presentEngines;
    garnet_sdma_pool_init(&pool_, gcVer, presentEngines, winStart, winSize, dev.bar2Size);
    for (uint32_t i = 0u; i < GARNET_SDMA_MAX_SLOTS; ++i) {
        rt_[i] = SdmaSlotRuntime{};
        gartSlotMc_[i] = 0ull;
        __atomic_store_n(&slotOwnerToken_[i], 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&slotPubRptr_[i], 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&slotPubFence_[i], 0ull, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&quiescing_, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&inFlight_, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&globalRetired_, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&globalEmitted_, 0ull, __ATOMIC_RELEASE);
    gBoundMgr = this;
    __atomic_store_n(&gBoundDev, static_cast<const DeviceContext *>(&dev), __ATOMIC_RELEASE);
    inited_ = true;
    IOLockUnlock(lock_);

    SDMA_UR_LOG("ready: gc=%#06x engines=%u slots=%u", gcVer, presentEngines, pool_.active_slots);
    return kIOReturnSuccess;
}

void SdmaUserRingManager::shutdown(DeviceContext &dev, GMCContext &gmc) {
    if (!inited_) return;
    (void)s3QuiesceAndDrain(dev, 200000u);

    // Drain any remaining active operations unconditionally before freeing lock_.
    while (__atomic_load_n(&inFlight_, __ATOMIC_SEQ_CST) != 0u) {
        IOSleep(1);
    }

    {
        ScopedGfxOffGuard gfxGuard(dev);
        IOLockLock(lock_);
        for (uint32_t i = 0u; i < GARNET_SDMA_MAX_SLOTS; ++i) {
            if (pool_.slots[i].leased || rt_[i].wb_cpu != nullptr || rt_[i].ring_owned_by_kernel) {
                const bool retain = pool_.quarantined || pool_.slots[i].unresolved_fence || !gfxGuard.ok();
                freeSlotBacking(dev, gmc, i, rt_[i], retain);
                (void)garnet_sdma_pool_release(&pool_, i, 0ull, /*force_teardown=*/true);
            }
            gartSlotMc_[i] = 0ull;
            __atomic_store_n(&slotOwnerToken_[i], 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&slotPubRptr_[i], 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&slotPubFence_[i], 0ull, __ATOMIC_RELEASE);
        }
        if (gBoundMgr == this) {
            gBoundMgr = nullptr;
            __atomic_store_n(&gBoundDev, static_cast<const DeviceContext *>(nullptr), __ATOMIC_RELEASE);
        }
        inited_ = false;
        IOLockUnlock(lock_);
    }

    if (lock_) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
}

uint32_t SdmaUserRingManager::activeSlots() const {
    if (!inited_ || pool_.quarantined) return 0u;
    return pool_.active_slots;
}

uint64_t SdmaUserRingManager::nowNs() const {
    if (clockFn_) return clockFn_();
#ifdef KERNEL
    uint64_t ticks = 0ull, ns = 0ull;
    clock_get_uptime(&ticks);
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns;
#else
    return 0ull;
#endif
}

bool SdmaUserRingManager::hasSlotFor(uint64_t sessionToken) {
    if (!inited_ || !lock_) return false;
    IOLockLock(lock_);
    const bool ok = garnet_sdma_pool_has_slot_for(&pool_, sessionToken);
    IOLockUnlock(lock_);
    return ok;
}

bool SdmaUserRingManager::isQuarantined() const {
    return pool_.quarantined;
}

bool SdmaUserRingManager::isS3Quiesced() const {
    return pool_.s3_quiesced || __atomic_load_n(&quiescing_, __ATOMIC_ACQUIRE) != 0u;
}

uint64_t SdmaUserRingManager::globalRetiredSeq() const {
    return __atomic_load_n(&globalRetired_, __ATOMIC_ACQUIRE);
}

uint64_t SdmaUserRingManager::globalEmittedSeq() const {
    return __atomic_load_n(&globalEmitted_, __ATOMIC_ACQUIRE);
}

void SdmaUserRingManager::pollWbProgress() {
    if (!inited_ || !lock_) return;
    if (!enterActiveOp()) return;
    IOLockLock(lock_);
    refreshGlobalRetired();
    IOLockUnlock(lock_);
    leaveActiveOp();
}

void SdmaUserRingManager::snapshotSessionSlotsNoLock(uint64_t sessionToken,
                                                     uint32_t *outOwnedMask,
                                                     uint64_t outRptr[GARNET_SDMA_MAX_SLOTS],
                                                     uint64_t outFence[GARNET_SDMA_MAX_SLOTS]) const {
    uint32_t mask = 0u;
    for (uint32_t i = 0u; i < GARNET_SDMA_MAX_SLOTS; ++i) {
        const uint64_t owner = __atomic_load_n(&slotOwnerToken_[i], __ATOMIC_ACQUIRE);
        const bool owned = (sessionToken != 0ull && owner == sessionToken);
        if (owned) mask |= (1u << i);
        if (outRptr)  outRptr[i]  = owned ? __atomic_load_n(&slotPubRptr_[i], __ATOMIC_ACQUIRE) : 0ull;
        if (outFence) outFence[i] = owned ? __atomic_load_n(&slotPubFence_[i], __ATOMIC_ACQUIRE) : 0ull;
    }
    if (outOwnedMask) *outOwnedMask = mask;
}

kern_return_t SdmaUserRingManager::queryCaps(const DeviceContext &dev,
                                             garnet_sdma_query_out *out) const {
    if (!out) return kIOReturnBadArgument;
    memset(out, 0, sizeof(*out));
    if (!inited_ || pool_.quarantined || dev.graphicsPowerQuarantined()) {
        return kIOReturnNotReady;
    }
    out->abi_version     = RDNA4N_ABI_VERSION;
    out->flags           = (pool_.active_slots > 0u) ? GARNET_SDMA_RING_F_KERNEL_ASYNC : 0u;
    out->sdma_instances  = sdmaInstances_;
    out->num_queues      = pool_.active_slots;
    out->ring_min_bytes  = GARNET_SDMA_RING_MIN_BYTES;
    out->ring_max_bytes  = GARNET_SDMA_RING_MAX_BYTES;
    out->max_wait_deps   = GARNET_SDMA_MAX_WAIT_DEPS;
    out->sdma_ip_version = garnet_sdma_ip_version_for_sku(gcVersion_, sdmaInstances_);
    return kIOReturnSuccess;
}

kern_return_t SdmaUserRingManager::allocSlotBacking(DeviceContext &dev, GMCContext &gmc,
                                                    uint32_t slotIdx, uint32_t modeFlags,
                                                    uint32_t ringBytes,
                                                    uint64_t callerRingGpuVa,
                                                    uint64_t callerWbGpuVa,
                                                    SdmaSlotRuntime &rt,
                                                    uint64_t *outRingGpuVa,
                                                    uint64_t *outWbGpuVa) {
    (void)slotIdx;
    rt = SdmaSlotRuntime{};

    if ((modeFlags & GARNET_SDMA_RING_F_DIRECT_USER) != 0u) {
        return kSdmaKrNotPermitted;
    }

    if (modeFlags != GARNET_SDMA_RING_F_KERNEL_ASYNC ||
        callerRingGpuVa != 0ull || callerWbGpuVa != 0ull) {
        return kIOReturnBadArgument;
    }

    VRAMAllocation ringAlloc{};
    {
        if (vramHooks_.lock) vramHooks_.lock(vramHooks_.ctx);
        const bool vramReady = gmc.vram_alloc.is_inited();
        const bool allocOk = vramReady && gmc.vram_alloc.alloc(ringBytes, kASPageSize, &ringAlloc);
        if (allocOk && vramHooks_.on_change) vramHooks_.on_change(vramHooks_.ctx);
        if (vramHooks_.unlock) vramHooks_.unlock(vramHooks_.ctx);
        if (!vramReady) return kIOReturnNotReady;
        if (!allocOk) return kIOReturnNoMemory;
    }
    auto freeRingAlloc = [&]() {
        if (vramHooks_.lock) vramHooks_.lock(vramHooks_.ctx);
        gmc.vram_alloc.free(ringAlloc);
        if (vramHooks_.on_change) vramHooks_.on_change(vramHooks_.ctx);
        if (vramHooks_.unlock) vramHooks_.unlock(vramHooks_.ctx);
    };
    if (ringAlloc.gpu_va < gmc.vram_start ||
        !bar0_range_ok(dev, ringAlloc.gpu_va - gmc.vram_start, ringBytes)) {
        freeRingAlloc();
        return kIOReturnBadArgument;
    }
    const uint64_t ringOff = ringAlloc.gpu_va - gmc.vram_start;
    bar0_memset_vram(dev, ringOff, 0u, ringBytes);
    amdgpu_hdp_flush(dev);

    SysMem wbMem{};
    kern_return_t r = sysmem_alloc(wbMem, GARNET_SDMA_PAGE_BYTES, kASPageSize);
    if (r != kIOReturnSuccess) {
        freeRingAlloc();
        return r;
    }
    uint64_t wbBus = 0ull;
    if (slotIdx < GARNET_SDMA_MAX_SLOTS && gmc.inited &&
        gmc.gart_pt_bus != 0ull && gmc.gart_size != 0ull) {
        // Reserve one fixed 4 KiB GART slot per SDMA user slot once, then reuse it
        // in-place on subsequent leases so gart_bump_offset never leaks.
        if (gartSlotMc_[slotIdx] == 0ull) {
            r = gmc_bind_existing(dev, gmc, wbMem.bus, wbMem.size, &gartSlotMc_[slotIdx]);
            if (r != kIOReturnSuccess) {
                sysmem_free(wbMem);
                freeRingAlloc();
                return r;
            }
        } else {
            const uint64_t off = gartSlotMc_[slotIdx] - gmc.gart_start;
            const uint64_t pteOff = gmc.gart_pt_vram_offset + (off / kAMDGPUGPUPageSize) * 8ull;
            if (!bar0_range_ok(dev, pteOff, 8ull)) {
                sysmem_free(wbMem);
                freeRingAlloc();
                return kIOReturnNoSpace;
            }
            const uint64_t pte = (wbMem.bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
            WBAR0_64_WC(dev, pteOff, pte);
            storeFence();
            amdgpu_hdp_flush(dev);
        }
        if (vramHooks_.flush_vmid0) vramHooks_.flush_vmid0(vramHooks_.ctx);
        wbBus = gartSlotMc_[slotIdx];
    } else {
        r = gmc_bind_existing(dev, gmc, wbMem.bus, wbMem.size, &wbBus);
        if (r != kIOReturnSuccess) {
            sysmem_free(wbMem);
            freeRingAlloc();
            return r;
        }
    }

    memset(wbMem.cpu, 0, GARNET_SDMA_PAGE_BYTES);
    sysmem_wmb();

    rt.ring_vram            = ringAlloc;
    rt.wb_mem               = wbMem;
    rt.ring_vram_off        = ringOff;
    rt.ring_owned_by_kernel = true;
    rt.wb_bus               = wbBus;
    rt.wb_cpu               = wbMem.cpu;
    rt.ring_size_dwords     = ringBytes / 4u;
    rt.ring_ptr_mask        = rt.ring_size_dwords - 1u;
    rt.last_known_rptr_dw   = 0ull;
    *outRingGpuVa           = ringAlloc.gpu_va;
    *outWbGpuVa             = wbBus;
    return kIOReturnSuccess;
}

void SdmaUserRingManager::freeSlotBacking(const DeviceContext &dev, GMCContext &gmc,
                                          uint32_t slotIdx, SdmaSlotRuntime &rt, bool retainDma) {
    // Fail-closed: never release DMA backing while the GPU may still read the ring or write WB.
    if (retainDma) return;
    if (rt.ring_owned_by_kernel && rt.ring_vram.size != 0u) {
        if (vramHooks_.lock) vramHooks_.lock(vramHooks_.ctx);
        gmc.vram_alloc.free(rt.ring_vram);
        if (vramHooks_.on_change) vramHooks_.on_change(vramHooks_.ctx);
        if (vramHooks_.unlock) vramHooks_.unlock(vramHooks_.ctx);
    }
    if (rt.wb_cpu != nullptr) {
        // Unbind fixed GART slot back to dummy_page_bus and flush VMID0 BEFORE freeing host RAM
        // so no stale SYSMEM_RW GART PTE ever points at recycled kernel pages.
        if (slotIdx < GARNET_SDMA_MAX_SLOTS && gartSlotMc_[slotIdx] != 0ull &&
            gmc.inited && gmc.gart_pt_bus != 0ull && gmc.gart_size != 0ull) {
            const uint64_t off = gartSlotMc_[slotIdx] - gmc.gart_start;
            const uint64_t pteOff = gmc.gart_pt_vram_offset + (off / kAMDGPUGPUPageSize) * 8ull;
            if (bar0_range_ok(dev, pteOff, 8ull)) {
                const uint64_t dummyPte = (gmc.dummy_page_bus != 0ull)
                    ? ((gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW)
                    : 0ull;
                WBAR0_64_WC(dev, pteOff, dummyPte);
                storeFence();
                amdgpu_hdp_flush(dev);
                if (vramHooks_.flush_vmid0) vramHooks_.flush_vmid0(vramHooks_.ctx);
            }
        }
        sysmem_free(rt.wb_mem);
    }
    rt = SdmaSlotRuntime{};
}

kern_return_t SdmaUserRingManager::programSlotHw(const DeviceContext &dev, uint32_t slotIdx) {
    if (slotIdx >= pool_.active_slots || !pool_.slots[slotIdx].leased) {
        return kIOReturnBadArgument;
    }
    const GarnetSdmaSlotState &st = pool_.slots[slotIdx];
    const SdmaSlotRuntime &rt = rt_[slotIdx];
    const GarnetSdmaSlotHw hw = garnet_sdma_slot_hw(slotIdx);

    const bool isKernelAsync = (st.mode_flags == GARNET_SDMA_RING_F_KERNEL_ASYNC);
    const uint64_t wbBase = isKernelAsync ? rt.wb_bus : st.wb_gpu_va;

    SDMAExtQueueConfig cfg{};
    cfg.ring_gpu_va        = st.ring_gpu_va;
    cfg.ring_size_dwords   = rt.ring_size_dwords;
    cfg.rptr_gpu_addr      = wbBase + GARNET_SDMA_WB_RPTR_OFFSET;
    cfg.wptr_poll_gpu_addr = wbBase + GARNET_SDMA_WB_WPTR_OFFSET;
    cfg.doorbell_dword     = hw.doorbell_dword;
    // Path (a) KERNEL_ASYNC: privileged VMID-0 ring fetches kernel VRAM/GART & switches to user VMID
    // via SDMA_OP_INDIRECT. Path (b) DIRECT_USER: unprivileged RB_PRIV=0 locked to user VMID 1..15.
    cfg.privileged         = isKernelAsync;
    cfg.vmid               = isKernelAsync ? 0u : st.vmid;
    cfg.enable_ib          = true;

    const kern_return_t kr = sdma_ext_queue_program(dev, hw.instance, hw.queue, cfg, /*callerHoldsGfxOff=*/true);
    if (kr == kIOReturnSuccess) {
        pool_.slots[slotIdx].hw_armed = true;
    }
    return kr;
}

uint64_t SdmaUserRingManager::readSlotRptrDwords(uint32_t slotIdx) const {
    if (slotIdx >= GARNET_SDMA_MAX_SLOTS || !rt_[slotIdx].wb_cpu) return 0ull;
    // SDMA v7.0 writes RPTR as a 64-bit byte offset; convert to dword offset.
    return wb_read64(rt_[slotIdx].wb_cpu, GARNET_SDMA_WB_RPTR_OFFSET) >> 2;
}

uint64_t SdmaUserRingManager::readSlotFenceSeq(uint32_t slotIdx) const {
    if (slotIdx >= GARNET_SDMA_MAX_SLOTS || !rt_[slotIdx].wb_cpu) return 0ull;
    // SDMA_OP_FENCE writes 32-bit sequence value; widen against emitted_seq window.
    const uint32_t obs = wb_read32(rt_[slotIdx].wb_cpu, GARNET_SDMA_WB_FENCE_OFFSET);
    const uint64_t emitted = pool_.slots[slotIdx].emitted_seq;
    const uint64_t retired = pool_.slots[slotIdx].retired_seq;
    if (emitted == 0ull || obs == 0u) return retired;
    uint64_t cand = (emitted & ~0xFFFFFFFFull) | static_cast<uint64_t>(obs);
    if (cand > emitted) {
        if (cand >= (1ull << 32)) cand -= (1ull << 32);
        else return retired;
    }
    return (cand > retired) ? cand : retired;
}

void SdmaUserRingManager::refreshGlobalRetired() {
    for (uint32_t i = 0u; i < pool_.active_slots; ++i) {
        if ((!pool_.slots[i].leased && !pool_.slots[i].unresolved_fence) || !rt_[i].wb_cpu) continue;
        const uint64_t r = readSlotFenceSeq(i);
        const uint64_t rptrDw = readSlotRptrDwords(i);
        garnet_sdma_slot_retire_up_to(&pool_.slots[i], r);
        __atomic_store_n(&slotPubRptr_[i], rptrDw << 2, __ATOMIC_RELEASE);
        __atomic_store_n(&slotPubFence_[i], pool_.slots[i].retired_seq, __ATOMIC_RELEASE);
    }
    const uint64_t emitted = __atomic_load_n(&globalEmitted_, __ATOMIC_ACQUIRE);
    const uint64_t contig = garnet_sdma_pool_contiguous_retired(&pool_, emitted);
    uint64_t cur = __atomic_load_n(&globalRetired_, __ATOMIC_RELAXED);
    while (contig > cur) {
        if (__atomic_compare_exchange_n(&globalRetired_, &cur, contig, true,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

kern_return_t SdmaUserRingManager::allocUserRing(DeviceContext &dev, GMCContext &gmc,
                                                 uint64_t sessionToken, uint32_t vmid,
                                                 const garnet_sdma_ring_alloc_in &in,
                                                 garnet_sdma_ring_alloc_out *out) {
    if (!inited_ || !out) return kIOReturnBadArgument;
    if (in.abi != RDNA4N_ABI_VERSION) return kIOReturnBadArgument;
    if ((in.flags & GARNET_SDMA_RING_F_DIRECT_USER) != 0u) return kSdmaKrNotPermitted;
    if (!garnet_sdma_mode_flags_valid(in.flags)) return kIOReturnBadArgument;
    if (dev.graphicsPowerQuarantined() || pool_.quarantined) return kSdmaKrAborted;
    if (!enterActiveOp()) return pool_.quarantined ? kSdmaKrAborted : kIOReturnNotReady;

    kern_return_t rc = kIOReturnSuccess;
    {
        ScopedGfxOffGuard gfxGuard(dev);
        if (!gfxGuard.ok()) {
            leaveActiveOp();
            return gfxGuard.status();
        }
        IOLockLock(lock_);

    if (pool_.quarantined) {
        rc = kSdmaKrAborted;
    } else if (pool_.s3_quiesced) {
        rc = kIOReturnNotReady;
    } else if (!garnet_sdma_ring_size_valid(in.ring_size_bytes)) {
        rc = kIOReturnBadArgument;
    } else if (in.ring_gpu_va != 0ull || in.wb_gpu_va != 0ull) {
        rc = kIOReturnBadArgument;
    } else {
        const uint64_t probeRingVa = 0x10000ull;
        const uint64_t probeWbVa   = 0x20000ull;
        GarnetSdmaUserRingDesc desc{};
        const uint32_t lrc = garnet_sdma_pool_lease(&pool_, sessionToken, vmid,
                                                    in.ring_size_bytes, probeRingVa, probeWbVa,
                                                    in.flags, in.preferred_slot, &desc);
        if (lrc != GARNET_SDMA_OK) {
            rc = pure_rc_to_kr(lrc);
        } else {
            uint64_t actualRingVa = 0ull;
            uint64_t actualWbVa = 0ull;
            SdmaSlotRuntime newRt{};
            rc = allocSlotBacking(dev, gmc, desc.slot_index, in.flags, in.ring_size_bytes,
                                  in.ring_gpu_va, in.wb_gpu_va, newRt,
                                  &actualRingVa, &actualWbVa);
            if (rc != kIOReturnSuccess) {
                (void)garnet_sdma_pool_release(&pool_, desc.slot_index, sessionToken, true);
            } else {
                pool_.slots[desc.slot_index].ring_gpu_va = actualRingVa;
                pool_.slots[desc.slot_index].wb_gpu_va = actualWbVa;
                desc.ring_gpu_va = actualRingVa;
                desc.wb_gpu_va = actualWbVa;
                rt_[desc.slot_index] = newRt;

                rc = programSlotHw(dev, desc.slot_index);
                if (rc != kIOReturnSuccess) {
                    freeSlotBacking(dev, gmc, desc.slot_index, rt_[desc.slot_index], /*retainDma=*/false);
                    (void)garnet_sdma_pool_release(&pool_, desc.slot_index, sessionToken, true);
                } else {
                    __atomic_store_n(&slotPubRptr_[desc.slot_index], 0ull, __ATOMIC_RELEASE);
                    __atomic_store_n(&slotPubFence_[desc.slot_index], 0ull, __ATOMIC_RELEASE);
                    __atomic_store_n(&slotOwnerToken_[desc.slot_index], sessionToken, __ATOMIC_RELEASE);
                    memset(out, 0, sizeof(*out));
                    out->slot_index                = desc.slot_index;
                    out->sdma_instance             = desc.sdma_instance;
                    out->sdma_queue                = desc.sdma_queue;
                    out->vmid                      = desc.vmid;
                    out->ring_size_bytes           = desc.ring_size_bytes;
                    /* Kernel rings doorbells exclusively; never export BAR2 offsets to userspace. */
                    out->doorbell_dword_index      = 0u;
                    out->doorbell_page_in_offset   = 0u;
                    out->flags                     = desc.flags;
                    out->ring_gpu_va               = 0ull;
                    out->doorbell_bar2_page_offset = 0ull;
                    out->wb_rptr_offset            = desc.wb_rptr_offset;
                    out->wb_wptr_offset            = desc.wb_wptr_offset;
                    out->wb_fence_offset           = desc.wb_fence_offset;
                    out->wb_timestamp_offset       = desc.wb_timestamp_offset;
                }
            }
        }
    }

        IOLockUnlock(lock_);
    }
    leaveActiveOp();
    return rc;
}

kern_return_t SdmaUserRingManager::freeUserRing(DeviceContext &dev, GMCContext &gmc,
                                                uint64_t sessionToken, uint32_t slotIndex) {
    if (!inited_) return kIOReturnNotReady;
    if (slotIndex >= GARNET_SDMA_MAX_SLOTS) return kIOReturnBadArgument;
    if (!enterActiveOp()) return pool_.quarantined ? kSdmaKrAborted : kIOReturnNotReady;

    kern_return_t qrc = kIOReturnSuccess;
    {
        ScopedGfxOffGuard gfxGuard(dev);
        IOLockLock(lock_);
        if (!pool_.slots[slotIndex].leased) {
            qrc = kIOReturnNotFound;
        } else if (sessionToken == 0ull || pool_.slots[slotIndex].session_token != sessionToken) {
            qrc = kSdmaKrNotPermitted;
        } else {
            const GarnetSdmaSlotHw hw = garnet_sdma_slot_hw(slotIndex);
            if (pool_.slots[slotIndex].hw_armed) {
                qrc = gfxGuard.ok()
                    ? sdma_ext_queue_quiesce(dev, hw.instance, hw.queue, 100000u, /*callerHoldsGfxOff=*/true)
                    : gfxGuard.status();
                if (qrc != kIOReturnSuccess) {
                    pool_.slots[slotIndex].unresolved_fence = true;
                }
            }

            const bool retain = pool_.quarantined || pool_.slots[slotIndex].unresolved_fence || !gfxGuard.ok();
            __atomic_store_n(&slotOwnerToken_[slotIndex], 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&slotPubRptr_[slotIndex], 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&slotPubFence_[slotIndex], 0ull, __ATOMIC_RELEASE);
            freeSlotBacking(dev, gmc, slotIndex, rt_[slotIndex], retain);
            (void)garnet_sdma_pool_release(&pool_, slotIndex, sessionToken, /*force_teardown=*/false);
        }
        IOLockUnlock(lock_);
    }
    leaveActiveOp();
    return qrc;
}

kern_return_t SdmaUserRingManager::submitAsyncIb(DeviceContext &dev, GMCContext &gmc,
                                                 uint64_t sessionToken, uint32_t vmid,
                                                 const garnet_sdma_submit_in &req,
                                                 const rdna4n_cs_ib *ibs,
                                                 const CrossQueueFenceMap &fenceMap,
                                                 garnet_sdma_submit_out *out) {
    if (!inited_ || !ibs || !out) return kIOReturnBadArgument;
    if (req.abi != RDNA4N_ABI_VERSION || req.num_ibs == 0u ||
        req.num_ibs > GARNET_SDMA_MAX_IBS_PER_SUBMIT ||
        req.num_waits > GARNET_SDMA_MAX_WAIT_DEPS ||
        (req.flags & ~GARNET_SDMA_SUBMIT_F_MASK) != 0u ||
        req.reserved[0] != 0ull || req.reserved[1] != 0ull ||
        req.reserved[2] != 0ull || req.reserved[3] != 0ull) {
        return kIOReturnBadArgument;
    }
    if (sessionToken == 0ull) return kSdmaKrNotPermitted;
    if (!garnet_sdma_vmid_valid_user(vmid)) return kSdmaKrNotPrivileged;
    if (dev.graphicsPowerQuarantined() || pool_.quarantined) return kSdmaKrAborted;
    if (!enterActiveOp()) return pool_.quarantined ? kSdmaKrAborted : kIOReturnNotReady;

    // Validate IBs upfront before taking any lock.
    for (uint32_t i = 0u; i < req.num_ibs; ++i) {
        if (ibs[i].ib_bytes == 0u || (ibs[i].ib_bytes & 3u) != 0u ||
            ibs[i].va_start == 0ull || (ibs[i].va_start & 31ull) != 0ull ||
            !garnet_sdma_va_canonical(ibs[i].va_start)) {
            leaveActiveOp();
            return kIOReturnBadArgument;
        }
    }
    const bool hasUserFence = (req.flags & GARNET_SDMA_SUBMIT_F_HAS_FENCE) != 0u;
    if (hasUserFence && (fenceMap.user_fence_gpu_va == 0ull || (fenceMap.user_fence_gpu_va & 7ull) != 0ull)) {
        leaveActiveOp();
        return kIOReturnBadArgument;
    }

    kern_return_t rc = kIOReturnSuccess;
    {
        ScopedGfxOffGuard gfxGuard(dev);
        if (!gfxGuard.ok()) {
            leaveActiveOp();
            return gfxGuard.status();
        }
        IOLockLock(lock_);

    if (pool_.quarantined) {
        rc = kSdmaKrAborted;
    } else if (pool_.s3_quiesced) {
        rc = kIOReturnNotReady;
    } else if (pool_.active_slots == 0u) {
        rc = kIOReturnUnsupported;
    } else {
        // Select or auto-lease a kernel-async slot owned by this session.
        uint32_t slotIdx = req.slot_index;
        // The slot of an earlier part can have moved on. That part has finished then, so any slot will do.
        if (slotIdx < pool_.active_slots && pool_.slots[slotIdx].leased && pool_.slots[slotIdx].auto_leased &&
            pool_.slots[slotIdx].session_token != sessionToken) {
            slotIdx = GARNET_SDMA_SLOT_ANY;
        }
        if (slotIdx == GARNET_SDMA_SLOT_ANY) {
            for (uint32_t i = 0u; i < pool_.active_slots; ++i) {
                if (pool_.slots[i].leased &&
                    pool_.slots[i].session_token == sessionToken &&
                    (pool_.slots[i].mode_flags & GARNET_SDMA_RING_F_KERNEL_ASYNC) != 0u) {
                    slotIdx = i;
                    break;
                }
            }
            if (slotIdx == GARNET_SDMA_SLOT_ANY) {
                GarnetSdmaUserRingDesc desc{};
                const uint32_t lrc = garnet_sdma_pool_lease(&pool_, sessionToken, vmid,
                                                            kSDMARingDefaultBytes, 0x10000ull, 0x20000ull,
                                                            GARNET_SDMA_RING_F_KERNEL_ASYNC,
                                                            GARNET_SDMA_SLOT_ANY, &desc);
                if (lrc == GARNET_SDMA_ERR_NO_RES) {
                    // Sessions stay open for hours, and Navi 44 has only two slots for all of them.
                    refreshGlobalRetired();
                    slotIdx = garnet_sdma_pool_take_idle(&pool_, sessionToken, vmid, nowNs());
                    if (slotIdx == GARNET_SDMA_SLOT_ANY) {
                        rc = pure_rc_to_kr(lrc);
                    } else {
                        __atomic_store_n(&slotOwnerToken_[slotIdx], sessionToken, __ATOMIC_RELEASE);
                    }
                } else if (lrc != GARNET_SDMA_OK) {
                    rc = pure_rc_to_kr(lrc);
                } else {
                    uint64_t actualRingVa = 0ull;
                    uint64_t actualWbVa = 0ull;
                    SdmaSlotRuntime newRt{};
                    rc = allocSlotBacking(dev, gmc, desc.slot_index, GARNET_SDMA_RING_F_KERNEL_ASYNC,
                                          kSDMARingDefaultBytes, 0ull, 0ull, newRt,
                                          &actualRingVa, &actualWbVa);
                    if (rc != kIOReturnSuccess) {
                        (void)garnet_sdma_pool_release(&pool_, desc.slot_index, sessionToken, true);
                    } else {
                        pool_.slots[desc.slot_index].ring_gpu_va = actualRingVa;
                        pool_.slots[desc.slot_index].wb_gpu_va = actualWbVa;
                        rt_[desc.slot_index] = newRt;
                        rc = programSlotHw(dev, desc.slot_index);
                        if (rc != kIOReturnSuccess) {
                            freeSlotBacking(dev, gmc, desc.slot_index, rt_[desc.slot_index], false);
                            (void)garnet_sdma_pool_release(&pool_, desc.slot_index, sessionToken, true);
                        } else {
                            __atomic_store_n(&slotPubRptr_[desc.slot_index], 0ull, __ATOMIC_RELEASE);
                            __atomic_store_n(&slotPubFence_[desc.slot_index], 0ull, __ATOMIC_RELEASE);
                            __atomic_store_n(&slotOwnerToken_[desc.slot_index], sessionToken, __ATOMIC_RELEASE);
                            pool_.slots[desc.slot_index].auto_leased = true;
                            slotIdx = desc.slot_index;
                        }
                    }
                }
            }
        } else {
            const uint32_t orc = garnet_sdma_pool_check_owner(&pool_, slotIdx, sessionToken);
            if (orc != GARNET_SDMA_OK) {
                rc = pure_rc_to_kr(orc);
            } else if ((pool_.slots[slotIdx].mode_flags & GARNET_SDMA_RING_F_KERNEL_ASYNC) == 0u ||
                       !rt_[slotIdx].ring_owned_by_kernel) {
                rc = kSdmaKrNotPermitted;
            } else if (pool_.slots[slotIdx].vmid != vmid) {
                refreshGlobalRetired();
                if (pool_.slots[slotIdx].inflight_count == 0u) {
                    pool_.slots[slotIdx].vmid = vmid;
                } else {
                    rc = kSdmaKrNotPrivileged;
                }
            }
        }

        if (rc == kIOReturnSuccess) {
            refreshGlobalRetired();

            GarnetSdmaCrossQueueDeps deps{};
            deps.num_waits = req.num_waits;
            for (uint32_t i = 0u; i < req.num_waits; ++i) {
                deps.wait_seqnos[i] = req.wait_seqnos[i];
            }

            uint64_t emittedArr[GARNET_RING_KIND_COUNT];
            uint64_t retiredArr[GARNET_RING_KIND_COUNT];
            for (uint32_t k = 0u; k < GARNET_RING_KIND_COUNT; ++k) {
                emittedArr[k] = fenceMap.emitted_by_ring[k];
                retiredArr[k] = fenceMap.retired_by_ring[k];
            }
            const uint64_t sdmaEmittedNow = __atomic_load_n(&globalEmitted_, __ATOMIC_ACQUIRE);
            const uint64_t sdmaRetiredNow = __atomic_load_n(&globalRetired_, __ATOMIC_ACQUIRE);
            if (sdmaEmittedNow > emittedArr[GARNET_RING_KIND_SDMA]) {
                emittedArr[GARNET_RING_KIND_SDMA] = sdmaEmittedNow;
            }
            if (sdmaRetiredNow > retiredArr[GARNET_RING_KIND_SDMA]) {
                retiredArr[GARNET_RING_KIND_SDMA] = sdmaRetiredNow;
            }

            const uint64_t nextRawSeq = pool_.next_sdma_seq;
            const uint32_t drc = garnet_sdma_validate_deps(&deps, nextRawSeq, emittedArr);
            if (drc != GARNET_SDMA_OK) {
                rc = pure_rc_to_kr(drc);
            } else {
                uint32_t pendingMask = 0u;
                (void)garnet_sdma_eval_deps_ready(&deps, retiredArr, &pendingMask);

                // Resolve per-dependency GPU fence addresses; fail closed if any pending
                // cross-queue dependency has no GPU fence address before touching the ring.
                uint64_t pollAddr[GARNET_SDMA_MAX_WAIT_DEPS] = {};
                uint32_t pollCount = 0u;
                for (uint32_t i = 0u; i < req.num_waits; ++i) {
                    if ((pendingMask & (1u << i)) == 0u) continue;
                    const uint32_t kind = garnet_seq_ring_kind(req.wait_seqnos[i]);
                    if (kind >= GARNET_RING_KIND_COUNT) {
                        rc = kIOReturnNotReady;
                        break;
                    }
                    uint64_t addr = 0ull;
                    if (kind == GARNET_RING_KIND_SDMA) {
                        const uint64_t waitRaw = garnet_seq_raw(req.wait_seqnos[i]);
                        const uint32_t depSlot = garnet_sdma_pool_find_inflight_slot(&pool_, waitRaw);
                        if (depSlot == GARNET_SDMA_SLOT_ANY) {
                            // Already retired out-of-order on its slot -> no GPU poll needed.
                            continue;
                        }
                        if (depSlot == slotIdx) {
                            // Same SDMA hardware queue is strictly FIFO -> no GPU poll needed.
                            continue;
                        }
                        addr = (rt_[depSlot].wb_bus != 0ull)
                                   ? (rt_[depSlot].wb_bus + GARNET_SDMA_WB_FENCE_OFFSET)
                                   : fenceMap.fence_gpu_addr[GARNET_RING_KIND_SDMA];
                    } else {
                        addr = fenceMap.fence_gpu_addr[kind];
                    }
                    if (addr == 0ull) {
                        rc = kIOReturnNotReady;
                        break;
                    }
                    pollAddr[i] = addr;
                    ++pollCount;
                }

                if (rc == kIOReturnSuccess) {
                    const bool emitGcr = (req.flags & GARNET_SDMA_SUBMIT_F_GCR_SYNC) != 0u;
                    GarnetSdmaTimelineBatch timelineBatch {};
                    const bool hasTimelineBatch = threadBatchTake(&timelineBatch) &&
                                                  timelineBatch.active &&
                                                  garnet_sdma_timeline_batch_addrs_valid(&timelineBatch);
                    // Account for up to 7 alignment NOPs before each 6-DW SDMA_OP_INDIRECT.
                    const uint32_t needDw =
                        pollCount * GARNET_SDMA_PKT_POLL_REGMEM_DW +
                        timelineBatch.num_waits * GARNET_SDMA_PKT_POLL_REGMEM_DW +
                        ((emitGcr || (hasTimelineBatch && timelineBatch.num_waits > 0u))
                             ? GARNET_SDMA_PKT_GCR_REQ_DW : 0u) +
                        req.num_ibs * (7u + GARNET_SDMA_PKT_INDIRECT_DW) +
                        ((timelineBatch.num_signals > 0u) ? GARNET_SDMA_PKT_GCR_REQ_DW : 0u) +
                        timelineBatch.num_signals * GARNET_SDMA_PKT_WRITE_DW +
                        (hasUserFence ? GARNET_SDMA_PKT_FENCE_DW : 0u) +
                        GARNET_SDMA_PKT_FENCE_DW +
                        GARNET_SDMA_PKT_TRAP_DW;

                    GarnetSdmaSlotState &slot = pool_.slots[slotIdx];
                    SdmaSlotRuntime &rt = rt_[slotIdx];
                    const uint64_t rptrDw = readSlotRptrDwords(slotIdx);
                    rt.last_known_rptr_dw = rptrDw;

                    if (slot.inflight_count >= GARNET_SDMA_SLOT_INFLIGHT_CAP ||
                        !garnet_sdma_ring_can_fit(slot.wptr_dw, rptrDw, rt.ring_size_dwords, needDw)) {
                        rc = kIOReturnNoSpace;
                    } else {
                        const GarnetSdmaSlotHw hw = garnet_sdma_slot_hw(slotIdx);
                        uint64_t wptrDw = slot.wptr_dw;
                        uint32_t emittedPolls = 0u;

                        // 1. Cross-queue GPU-side waits (zero CPU stall).
                        for (uint32_t i = 0u; i < req.num_waits; ++i) {
                            if (pollAddr[i] == 0ull) continue;
                            uint32_t pkt[GARNET_SDMA_PKT_POLL_REGMEM_DW];
                            const uint32_t refLo = static_cast<uint32_t>(garnet_seq_raw(req.wait_seqnos[i]));
                            garnet_sdma_pkt_poll_regmem(pkt, pollAddr[i],
                                                        refLo, 0xFFFFFFFFu, 10u, 0xFFFu);
                            ring_emit_dwords(dev, rt, wptrDw, pkt, GARNET_SDMA_PKT_POLL_REGMEM_DW);
                            ++emittedPolls;
                        }
                        for (uint32_t i = 0u; i < timelineBatch.num_waits; ++i) {
                            uint32_t pkt[GARNET_SDMA_PKT_POLL_REGMEM_DW];
                            const auto &op = timelineBatch.waits[i];
                            garnet_sdma_pkt_poll_regmem(pkt, op.wb_gpu_addr,
                                                        static_cast<uint32_t>(op.value),
                                                        0xFFFFFFFFu, 10u, 0xFFFu);
                            ring_emit_dwords(dev, rt, wptrDw, pkt, GARNET_SDMA_PKT_POLL_REGMEM_DW);
                            ++emittedPolls;
                        }

                        // 2. Optional GL2 WB+INV cache rinse for user VMID.
                        if (emitGcr || timelineBatch.num_waits > 0u) {
                            uint32_t pkt[GARNET_SDMA_PKT_GCR_REQ_DW];
                            garnet_sdma_pkt_gcr_req_vmid(pkt, vmid);
                            ring_emit_dwords(dev, rt, wptrDw, pkt, GARNET_SDMA_PKT_GCR_REQ_DW);
                        }

                        // 3. User SDMA indirect buffers (pad with NOPs so packet tail lands on 8-DW boundary).
                        static const uint32_t kZeroNops[7] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u };
                        for (uint32_t i = 0u; i < req.num_ibs; ++i) {
                            const uint32_t pad = garnet_sdma_ib_align_nops(wptrDw);
                            if (pad > 0u) {
                                ring_emit_dwords(dev, rt, wptrDw, kZeroNops, pad);
                            }
                            uint32_t pkt[GARNET_SDMA_PKT_INDIRECT_DW];
                            garnet_sdma_pkt_indirect(pkt, ibs[i].va_start, ibs[i].ib_bytes / 4u, vmid);
                            ring_emit_dwords(dev, rt, wptrDw, pkt, GARNET_SDMA_PKT_INDIRECT_DW);
                        }

                        // 4. GL2 writeback before timeline writeback lands.
                        if (timelineBatch.num_signals > 0u) {
                            uint32_t pkt[GARNET_SDMA_PKT_GCR_REQ_DW];
                            garnet_sdma_pkt_gcr_req_vmid(pkt, vmid);
                            ring_emit_dwords(dev, rt, wptrDw, pkt, GARNET_SDMA_PKT_GCR_REQ_DW);
                        }

                        // 5. 64-bit timeline signal writes (lo32/hi32, count_dw - 1 encoding).
                        for (uint32_t i = 0u; i < timelineBatch.num_signals; ++i) {
                            uint32_t pkt[GARNET_SDMA_PKT_WRITE_DW];
                            const auto &op = timelineBatch.signals[i];
                            (void)garnet_sdma_pkt_write_linear_u64(pkt, op.wb_gpu_addr, op.value);
                            ring_emit_dwords(dev, rt, wptrDw, pkt, GARNET_SDMA_PKT_WRITE_DW);
                        }

                        // 6. Optional user fence before kernel seqno.
                        if (hasUserFence) {
                            uint32_t pkt[GARNET_SDMA_PKT_FENCE_DW];
                            garnet_sdma_pkt_fence(pkt, fenceMap.user_fence_gpu_va,
                                                  static_cast<uint32_t>(nextRawSeq));
                            ring_emit_dwords(dev, rt, wptrDw, pkt, GARNET_SDMA_PKT_FENCE_DW);
                        }

                        // 7. Kernel monotonic seqno fence + interrupt trap.
                        {
                            uint32_t fpkt[GARNET_SDMA_PKT_FENCE_DW];
                            garnet_sdma_pkt_fence(fpkt, rt.wb_bus + GARNET_SDMA_WB_FENCE_OFFSET,
                                                  static_cast<uint32_t>(nextRawSeq));
                            ring_emit_dwords(dev, rt, wptrDw, fpkt, GARNET_SDMA_PKT_FENCE_DW);

                            uint32_t tpkt[GARNET_SDMA_PKT_TRAP_DW];
                            garnet_sdma_pkt_trap(tpkt, (slotIdx << 24) | (req.ctx_id & 0xFFFFu));
                            ring_emit_dwords(dev, rt, wptrDw, tpkt, GARNET_SDMA_PKT_TRAP_DW);
                        }

                        const uint64_t wptrBytes = wptrDw << 2;
                        wb_write64(rt.wb_cpu, GARNET_SDMA_WB_WPTR_OFFSET, wptrBytes);
                        rc = sdma_ext_queue_kick_doorbell(dev, hw.doorbell_dword, wptrBytes);
                        if (rc == kIOReturnSuccess) {
                            slot.wptr_dw = wptrDw;
                            slot.last_submit_ns = nowNs();
                            (void)garnet_sdma_slot_record_emit(&slot, nextRawSeq);
                            pool_.next_sdma_seq = nextRawSeq + 1ull;
                            rt.last_poll_regmem_count = emittedPolls;
                            __atomic_store_n(&globalEmitted_, nextRawSeq, __ATOMIC_RELEASE);

                            memset(out, 0, sizeof(*out));
                            out->seqno      = garnet_seq_make_sdma(nextRawSeq);
                            out->wptr_bytes = wptrBytes;
                            out->slot_index = slotIdx;
                            out->flags      = (emittedPolls > 0u) ? GARNET_SDMA_SUBMIT_OUT_GPU_WAIT : 0u;
                        }
                    }
                }
            }
        }
    }

        IOLockUnlock(lock_);
    }
    leaveActiveOp();
    return rc;
}

kern_return_t SdmaUserRingManager::waitSeq(const DeviceContext &dev, uint64_t taggedSeq,
                                           uint64_t timeoutUs, bool *outBusy,
                                           uint64_t *outRetired, uint64_t *outEmitted) {
    if (!inited_ || !outBusy) return kIOReturnBadArgument;
    if (garnet_seq_ring_kind(taggedSeq) != GARNET_RING_KIND_SDMA) return kIOReturnBadArgument;
    if (pool_.quarantined || dev.graphicsPowerQuarantined()) return kSdmaKrAborted;
    if (!enterActiveOp()) return pool_.quarantined ? kSdmaKrAborted : kIOReturnNotReady;

    const uint64_t targetRaw = garnet_seq_raw(taggedSeq);
    uint64_t elapsed = 0ull;

    while (true) {
        if (__atomic_load_n(&quiescing_, __ATOMIC_ACQUIRE) != 0u) {
            leaveActiveOp();
            return pool_.quarantined ? kSdmaKrAborted : kIOReturnNotReady;
        }
        IOLockLock(lock_);
        refreshGlobalRetired();
        const uint64_t ret = __atomic_load_n(&globalRetired_, __ATOMIC_ACQUIRE);
        const uint64_t emit = __atomic_load_n(&globalEmitted_, __ATOMIC_ACQUIRE);
        const bool hung = pool_.quarantined || dev.graphicsPowerQuarantined();
        const bool done = (targetRaw == 0ull) ||
                          (targetRaw <= ret) ||
                          (targetRaw <= emit && !garnet_sdma_pool_seq_is_inflight(&pool_, targetRaw));
        IOLockUnlock(lock_);

        if (outRetired) *outRetired = garnet_seq_make_sdma(ret);
        if (outEmitted) *outEmitted = garnet_seq_make_sdma(emit);

        if (hung) {
            leaveActiveOp();
            return kSdmaKrAborted;
        }
        if (done) {
            *outBusy = false;
            leaveActiveOp();
            return kIOReturnSuccess;
        }
        if (elapsed >= timeoutUs) {
            *outBusy = true;
            leaveActiveOp();
            return kIOReturnSuccess;
        }
        if (elapsed < 1000u) { IODelay(20); elapsed += 20u; }
        else                 { IOSleep(1);  elapsed += 1000u; }
    }
}

bool SdmaUserRingManager::isSeqRetired(uint64_t rawSeq) {
    if (rawSeq == 0ull || !inited_ || !lock_) return true;
    if (__atomic_load_n(&globalRetired_, __ATOMIC_ACQUIRE) >= rawSeq) return true;
    if (!enterActiveOp()) return false;
    IOLockLock(lock_);
    refreshGlobalRetired();
    const bool hung = pool_.quarantined;
    const uint64_t ret = __atomic_load_n(&globalRetired_, __ATOMIC_ACQUIRE);
    const uint64_t emit = __atomic_load_n(&globalEmitted_, __ATOMIC_ACQUIRE);
    const bool done = !hung && ((rawSeq <= ret) ||
                                (rawSeq <= emit && !garnet_sdma_pool_seq_is_inflight(&pool_, rawSeq)));
    IOLockUnlock(lock_);
    leaveActiveOp();
    return done;
}

kern_return_t SdmaUserRingManager::waitSlotSeqs(const DeviceContext &dev,
                                                uint64_t seqs[GARNET_SDMA_MAX_SLOTS],
                                                uint64_t timeoutUs, bool *outBusy) {
    if (!seqs || !outBusy) return kIOReturnBadArgument;
    for (uint64_t elapsed = 0ull;;) {
        bool pending = false;
        for (uint32_t i = 0u; i < GARNET_SDMA_MAX_SLOTS; ++i) {
            if (seqs[i] != 0ull && isSeqRetired(seqs[i])) seqs[i] = 0ull;
            pending = pending || (seqs[i] != 0ull);
        }
        *outBusy = pending;
        if (!pending) return kIOReturnSuccess;
        if (pool_.quarantined || dev.graphicsPowerQuarantined()) return kSdmaKrAborted;
        if (__atomic_load_n(&quiescing_, __ATOMIC_ACQUIRE) != 0u) return kIOReturnNotReady;
        if (elapsed >= timeoutUs) return kIOReturnSuccess;
        if (elapsed < 1000u) { IODelay(20); elapsed += 20u; }
        else                 { IOSleep(1);  elapsed += 1000u; }
    }
}

bool SdmaUserRingManager::releaseSession(DeviceContext &dev, GMCContext &gmc, uint64_t sessionToken) {
    if (!inited_ || sessionToken == 0ull) return true;
    if (!enterActiveOp()) return !pool_.quarantined;
    bool allClean = true;
    {
        ScopedGfxOffGuard gfxGuard(dev);
        IOLockLock(lock_);
        if (pool_.quarantined) allClean = false;
        for (uint32_t i = 0u; i < GARNET_SDMA_MAX_SLOTS; ++i) {
            if (!pool_.slots[i].leased || pool_.slots[i].session_token != sessionToken) continue;
            const GarnetSdmaSlotHw hw = garnet_sdma_slot_hw(i);
            if (pool_.slots[i].hw_armed) {
                const kern_return_t qrc = gfxGuard.ok()
                    ? sdma_ext_queue_quiesce(dev, hw.instance, hw.queue, 100000u, /*callerHoldsGfxOff=*/true)
                    : gfxGuard.status();
                if (qrc != kIOReturnSuccess) {
                    pool_.slots[i].unresolved_fence = true;
                    allClean = false;
                }
            }
            const bool retain = pool_.quarantined || pool_.slots[i].unresolved_fence || !gfxGuard.ok();
            if (retain) allClean = false;
            __atomic_store_n(&slotOwnerToken_[i], 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&slotPubRptr_[i], 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&slotPubFence_[i], 0ull, __ATOMIC_RELEASE);
            freeSlotBacking(dev, gmc, i, rt_[i], retain);
            (void)garnet_sdma_pool_release(&pool_, i, sessionToken, /*force_teardown=*/true);
        }
        IOLockUnlock(lock_);
    }
    leaveActiveOp();
    return allClean;
}

void SdmaUserRingManager::quarantineOnHang(const DeviceContext &dev) {
    if (!inited_ || !lock_) return;
    __atomic_store_n(&quiescing_, 1u, __ATOMIC_SEQ_CST);
    ScopedGfxOffGuard gfxGuard(dev);
    IOLockLock(lock_);
    pool_.quarantined = true;
    for (uint32_t i = 0u; i < pool_.active_slots; ++i) {
        if (!pool_.slots[i].hw_armed) continue;
        if (gfxGuard.ok()) {
            const GarnetSdmaSlotHw hw = garnet_sdma_slot_hw(i);
            (void)sdma_ext_queue_quiesce(dev, hw.instance, hw.queue, 0u, /*callerHoldsGfxOff=*/true);
        }
        pool_.slots[i].hw_armed = false;
        pool_.slots[i].unresolved_fence = true;
    }
    IOLockUnlock(lock_);
}

void SdmaUserRingManager::rebindSessionVmid(uint64_t sessionToken, uint32_t newVmid) {
    if (!inited_ || !lock_ || sessionToken == 0ull || !garnet_sdma_vmid_valid_user(newVmid)) return;
    // Do not gate on enterActiveOp(): S3 resume rebinds VMIDs while quiescing_ == 1 before
    // s3ResumeReprogram() re-arms hardware. For live DIRECT_USER slots, reprogram RB_VMID.
    auto doRebind = [&](const DeviceContext *guardedDev, bool guardOk) {
        IOLockLock(lock_);
        for (uint32_t i = 0u; i < GARNET_SDMA_MAX_SLOTS; ++i) {
            if (!pool_.slots[i].leased || pool_.slots[i].session_token != sessionToken) continue;
            const uint32_t oldVmid = pool_.slots[i].vmid;
            pool_.slots[i].vmid = newVmid;
            if (oldVmid != newVmid &&
                (pool_.slots[i].mode_flags & GARNET_SDMA_RING_F_DIRECT_USER) != 0u &&
                pool_.slots[i].hw_armed) {
                const DeviceContext *curDev = __atomic_load_n(&gBoundDev, __ATOMIC_ACQUIRE);
                if (!pool_.s3_quiesced && !pool_.quarantined && gBoundMgr == this &&
                    curDev != nullptr && curDev == guardedDev && guardOk) {
                    const GarnetSdmaSlotHw hw = garnet_sdma_slot_hw(i);
                    (void)sdma_ext_queue_quiesce(*curDev, hw.instance, hw.queue, 50000u, /*callerHoldsGfxOff=*/true);
                    pool_.slots[i].hw_armed = false;
                    (void)programSlotHw(*curDev, i);
                } else {
                    pool_.slots[i].hw_armed = false;
                }
            }
        }
        IOLockUnlock(lock_);
    };
    const DeviceContext *snapDev = __atomic_load_n(&gBoundDev, __ATOMIC_ACQUIRE);
    if (snapDev) {
        ScopedGfxOffGuard gfxGuard(*snapDev);
        doRebind(snapDev, gfxGuard.ok());
    } else {
        doRebind(nullptr, false);
    }
}

kern_return_t SdmaUserRingManager::s3QuiesceAndDrain(const DeviceContext &dev, uint64_t timeoutUs) {
    if (!inited_) return kIOReturnSuccess;

    // Dekker publish: block new entrants before waiting for active ops to drain.
    __atomic_store_n(&quiescing_, 1u, __ATOMIC_SEQ_CST);
    uint64_t spinUs = 0ull;
    while (__atomic_load_n(&inFlight_, __ATOMIC_SEQ_CST) != 0u && spinUs < timeoutUs) {
        if (spinUs < 1000u) { IODelay(20); spinUs += 20u; }
        else                { IOSleep(1);  spinUs += 1000u; }
    }
    if (__atomic_load_n(&inFlight_, __ATOMIC_SEQ_CST) != 0u) {
        return kIOReturnTimeout;
    }

    kern_return_t firstErr = kIOReturnSuccess;
    ScopedGfxOffGuard gfxGuard(dev);
    IOLockLock(lock_);
    pool_.s3_quiesced = true;
    for (uint32_t i = 0u; i < pool_.active_slots; ++i) {
        if (!pool_.slots[i].leased || !pool_.slots[i].hw_armed) continue;
        const GarnetSdmaSlotHw hw = garnet_sdma_slot_hw(i);
        const kern_return_t qrc = gfxGuard.ok()
            ? sdma_ext_queue_quiesce(dev, hw.instance, hw.queue, timeoutUs, /*callerHoldsGfxOff=*/true)
            : gfxGuard.status();
        pool_.slots[i].hw_armed = false;
        if (qrc != kIOReturnSuccess) {
            pool_.slots[i].unresolved_fence = true;
            if (firstErr == kIOReturnSuccess) firstErr = qrc;
        }
    }
    IOLockUnlock(lock_);
    return firstErr;
}

kern_return_t SdmaUserRingManager::s3ResumeReprogram(DeviceContext &dev) {
    if (!inited_) return kIOReturnSuccess;
    if (dev.graphicsPowerQuarantined()) return kSdmaKrAborted;

    ScopedGfxOffGuard gfxGuard(dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    IOLockLock(lock_);
    gBoundMgr = this;
    __atomic_store_n(&gBoundDev, static_cast<const DeviceContext *>(&dev), __ATOMIC_RELEASE);
    if (pool_.quarantined) {
        IOLockUnlock(lock_);
        return kSdmaKrAborted;
    }

    // Re-program NBIF S2A SDMA doorbell range before re-arming any ext-queue.
    const uint32_t rangeOff  = sdma_nbif_doorbell_range_offset(dev.doorbell.index);
    const uint32_t rangeSize = sdma_nbif_doorbell_range_size(dev.doorbell.index);
    (void)nbif_v6_3_1_sdma_doorbell_range(dev, 0, true,
                                          static_cast<int>(rangeOff),
                                          static_cast<int>(rangeSize));

    kern_return_t firstErr = kIOReturnSuccess;
    for (uint32_t i = 0u; i < pool_.active_slots; ++i) {
        if (!pool_.slots[i].leased || pool_.slots[i].unresolved_fence) continue;
        // Re-zero VRAM ring buffer lost across S3 power-off before re-arming HW.
        if (rt_[i].ring_owned_by_kernel && rt_[i].ring_vram.size > 0u) {
            const uint64_t ringBytes = static_cast<uint64_t>(rt_[i].ring_size_dwords) * 4ull;
            if (!bar0_range_ok(dev, rt_[i].ring_vram_off, ringBytes)) {
                if (firstErr == kIOReturnSuccess) firstErr = kIOReturnBadArgument;
                continue;
            }
            bar0_memset_vram(dev, rt_[i].ring_vram_off, 0u, ringBytes);
            amdgpu_hdp_flush(dev);
        }
        // Reset ring pointers cleanly on post-resume re-init.
        pool_.slots[i].wptr_dw = 0ull;
        rt_[i].last_known_rptr_dw = 0ull;
        __atomic_store_n(&slotPubRptr_[i], 0ull, __ATOMIC_RELEASE);
        if (rt_[i].wb_cpu) {
            wb_write64(rt_[i].wb_cpu, GARNET_SDMA_WB_RPTR_OFFSET, 0ull);
            wb_write64(rt_[i].wb_cpu, GARNET_SDMA_WB_WPTR_OFFSET, 0ull);
        }
        const kern_return_t prc = programSlotHw(dev, i);
        if (prc != kIOReturnSuccess && firstErr == kIOReturnSuccess) {
            firstErr = prc;
        }
    }

    if (firstErr == kIOReturnSuccess) {
        pool_.s3_quiesced = false;
        __atomic_store_n(&quiescing_, 0u, __ATOMIC_SEQ_CST);
    }
    IOLockUnlock(lock_);
    return firstErr;
}

} // namespace sdma_user
} // namespace amdgpu
