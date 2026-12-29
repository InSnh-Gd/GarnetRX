// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel User-Space SDMA Transfer Ring & Cross-Queue Async DMA Engine.
//
// Integration notes for GarnetNativeClient.cpp / GarnetDriver.cpp (<30 lines total):
//   1. GarnetNativeABI.h: append RDNA4N_SEQ_RING_SDMA (1ull << 60), RDNA4N_HW_IP_SDMA (3u),
//      RDNA4N_CAP_ASYNC_SDMA (1u << 15), and selectors 40..43 from sdma_user_ring_pure.h.
//   2. GarnetDriver::init / S3 suspend / S3 resume:
//        - After sdma_init_full: gSdmaUserRings.init(dev, gmc, sdma);
//        - In S3 quiesce:        gSdmaUserRings.s3QuiesceAndDrain(dev, 200000u);
//        - In S3 resume:         gSdmaUserRings.s3ResumeReprogram(dev);
//        - On GPU hang:          gSdmaUserRings.quarantineOnHang(dev);
//   3. GarnetNativeClient::externalMethod:
//        - RDNA4N_SEL_QUERYINFO: set RDNA4N_CAP_ASYNC_SDMA when gSdmaUserRings.activeSlots() > 0.
//        - GARNET_SEL_SDMA_QUERY (43):      gSdmaUserRings.queryCaps(dev, out);
//        - GARNET_SEL_SDMA_RING_ALLOC (40): gSdmaUserRings.allocUserRing(dev, gmc, token, vmid, in, out);
//        - GARNET_SEL_SDMA_RING_FREE (41):  gSdmaUserRings.freeUserRing(dev, gmc, token, slot);
//        - GARNET_SEL_SDMA_SUBMIT (42):     gSdmaUserRings.submitAsyncIb(dev, gmc, token, vmid, in, ibs, fenceMap, out);
//        - RDNA4N_SEL_WAITSEQ:              if (garnet_seq_ring_kind(seq) == GARNET_RING_KIND_SDMA)
//                                               return gSdmaUserRings.waitSeq(dev, seq, timeoutUs, &busy, &ret, &emit);
//        - Session teardown (clientClose):  gSdmaUserRings.releaseSession(dev, gmc, token);
//   Lock ordering: SdmaUserRingManager owns its own per-manager lock and never acquires
//   GFX or Compute ring submission locks.

#pragma once

#include <stdint.h>

#include "GarnetNativeABI.h"
#include "amdgpu_gmc.h"
#include "amdgpu_regs.h"
#include "amdgpu_sdma.h"
#include "amdgpu_sysmem.h"
#include "amdgpu_vram.h"
#include "sdma_user_ring_pure.h"

namespace amdgpu {
namespace sdma_user {

#ifdef KERNEL
inline constexpr kern_return_t kSdmaKrNoResources   = kIOReturnNoResources;
inline constexpr kern_return_t kSdmaKrNotPrivileged = kIOReturnNotPrivileged;
inline constexpr kern_return_t kSdmaKrNotPermitted  = kIOReturnNotPermitted;
inline constexpr kern_return_t kSdmaKrBusy          = kIOReturnBusy;
inline constexpr kern_return_t kSdmaKrAborted       = kIOReturnAborted;
#else
inline constexpr kern_return_t kSdmaKrNoResources   = static_cast<kern_return_t>(GARNET_SDMA_ERR_NO_RES);
inline constexpr kern_return_t kSdmaKrNotPrivileged = static_cast<kern_return_t>(GARNET_SDMA_ERR_NOT_PRIV);
inline constexpr kern_return_t kSdmaKrNotPermitted  = static_cast<kern_return_t>(GARNET_SDMA_ERR_NOT_PERM);
inline constexpr kern_return_t kSdmaKrBusy          = static_cast<kern_return_t>(GARNET_SDMA_ERR_BUSY);
inline constexpr kern_return_t kSdmaKrAborted       = static_cast<kern_return_t>(GARNET_SDMA_ERR_ABORTED);
#endif

// GPU-accessible 32-bit VMID-0 fence writeback addresses for cross-queue SDMA_OP_POLL_REGMEM waits.
// A pending cross-queue dependency whose fence_gpu_addr[kind] == 0 fails closed (kIOReturnNotReady).
struct CrossQueueFenceMap {
    uint64_t fence_gpu_addr[GARNET_RING_KIND_COUNT];
    uint64_t emitted_by_ring[GARNET_RING_KIND_COUNT];
    uint64_t retired_by_ring[GARNET_RING_KIND_COUNT];
    uint64_t user_fence_gpu_va; // Kernel-mapped VMID-0 GPU address of user fence BO when HAS_FENCE is set.
};

struct SdmaSlotRuntime {
    VRAMAllocation ring_vram {};
    SysMem         wb_mem {};
    uint64_t       ring_vram_off { 0ull };
    bool           ring_owned_by_kernel { false };
    uint64_t       wb_bus { 0ull };
    void          *wb_cpu { nullptr };
    uint32_t       ring_size_dwords { 0u };
    uint32_t       ring_ptr_mask { 0u };
    uint64_t       last_known_rptr_dw { 0ull };
    uint32_t       last_poll_regmem_count { 0u };
};

// Optional VRAM pool serialization hooks (lock order: SdmaUserRingManager::lock_ -> vramLock).
// Never held across blocking GPU waits; on_change runs while vramLock is held.
struct SdmaVramLockHooks {
    void (*lock)(void *ctx) { nullptr };
    void (*unlock)(void *ctx) { nullptr };
    void (*on_change)(void *ctx) { nullptr };
    void (*flush_vmid0)(void *ctx) { nullptr };
    void *ctx { nullptr };
};

class SdmaUserRingManager {
public:
    SdmaUserRingManager() = default;

    void setVramLockHooks(const SdmaVramLockHooks &hooks) { vramHooks_ = hooks; }

    kern_return_t init(DeviceContext &dev, const SDMAContext &sdma);
    void shutdown(DeviceContext &dev, GMCContext &gmc);

    uint32_t activeSlots() const;
    // False when other sessions hold every slot, so a submit could only fail.
    bool hasSlotFor(uint64_t sessionToken);
    // Replaces the clock for offline tests.
    void setClockForTest(uint64_t (*fn)()) { clockFn_ = fn; }
    bool isQuarantined() const;
    bool isS3Quiesced() const;
    bool isSeqRetired(uint64_t rawSeq);

    kern_return_t queryCaps(const DeviceContext &dev, garnet_sdma_query_out *out) const;

    // Path (b): Direct User-Space Mapped SDMA Ring + single-page BAR2 Doorbell.
    kern_return_t allocUserRing(DeviceContext &dev, GMCContext &gmc,
                                uint64_t sessionToken, uint32_t vmid,
                                const garnet_sdma_ring_alloc_in &in,
                                garnet_sdma_ring_alloc_out *out);

    kern_return_t freeUserRing(DeviceContext &dev, GMCContext &gmc,
                               uint64_t sessionToken, uint32_t slotIndex);

    // Path (a): Kernel-mediated Async SDMA IB Submit (zero GFX/Compute ring lock).
    kern_return_t submitAsyncIb(DeviceContext &dev, GMCContext &gmc,
                                uint64_t sessionToken, uint32_t vmid,
                                const garnet_sdma_submit_in &req,
                                const rdna4n_cs_ib *ibs,
                                const CrossQueueFenceMap &fenceMap,
                                garnet_sdma_submit_out *out);

    kern_return_t waitSeq(const DeviceContext &dev, uint64_t taggedSeq,
                          uint64_t timeoutUs, bool *outBusy,
                          uint64_t *outRetired, uint64_t *outEmitted);

    // Wait for the last job of each slot; one timeout covers all of them. Slots finish out of
    // order, so the highest seqno alone proves nothing about the others. Finished entries are
    // set to 0; *outBusy is true while any remain.
    kern_return_t waitSlotSeqs(const DeviceContext &dev, uint64_t seqs[GARNET_SDMA_MAX_SLOTS],
                               uint64_t timeoutUs, bool *outBusy);

    // Strict per-session cleanup on client close or process exit.
    // Returns true if all session slots quiesced cleanly; false if any slot timed out or hung.
    bool releaseSession(DeviceContext &dev, GMCContext &gmc, uint64_t sessionToken);

    // GPU-hang quarantine: disables all ext-queues fail-closed and retains DMA backing.
    void quarantineOnHang(const DeviceContext &dev);

    // S3 Dekker quiesce/drain and post-resume hardware re-programming.
    void rebindSessionVmid(uint64_t sessionToken, uint32_t newVmid);
    kern_return_t s3QuiesceAndDrain(const DeviceContext &dev, uint64_t timeoutUs);
    kern_return_t s3ResumeReprogram(DeviceContext &dev);

    // Read-only diagnostics & lock-free per-session seqno page snapshot.
    const GarnetSdmaSlotPool &poolState() const { return pool_; }
    const SdmaSlotRuntime &slotRuntime(uint32_t slot) const { return rt_[slot]; }
    uint64_t globalRetiredSeq() const;
    uint64_t globalEmittedSeq() const;
    void pollWbProgress();
    void snapshotSessionSlotsNoLock(uint64_t sessionToken,
                                    uint32_t *outOwnedMask,
                                    uint64_t outRptr[GARNET_SDMA_MAX_SLOTS],
                                    uint64_t outFence[GARNET_SDMA_MAX_SLOTS]) const;

private:
    bool enterActiveOp();
    void leaveActiveOp();

    kern_return_t allocSlotBacking(DeviceContext &dev, GMCContext &gmc,
                                   uint32_t slotIdx, uint32_t modeFlags,
                                   uint32_t ringBytes, uint64_t callerRingGpuVa,
                                   uint64_t callerWbGpuVa, SdmaSlotRuntime &rt,
                                   uint64_t *outRingGpuVa, uint64_t *outWbGpuVa);
    void freeSlotBacking(const DeviceContext &dev, GMCContext &gmc, uint32_t slotIdx,
                         SdmaSlotRuntime &rt, bool retainDma);
    kern_return_t programSlotHw(const DeviceContext &dev, uint32_t slotIdx);
    uint64_t readSlotRptrDwords(uint32_t slotIdx) const;
    uint64_t readSlotFenceSeq(uint32_t slotIdx) const;
    void refreshGlobalRetired();

    IOLock              *lock_ { nullptr };
    SdmaVramLockHooks    vramHooks_ {};
    bool                 inited_ { false };
    uint32_t             gcVersion_ { 0u };
    uint32_t             sdmaInstances_ { 0u };
    GarnetSdmaSlotPool   pool_ {};
    SdmaSlotRuntime      rt_[GARNET_SDMA_MAX_SLOTS] {};
    uint64_t             gartSlotMc_[GARNET_SDMA_MAX_SLOTS] {};

    // Dekker quiesce handshake: set quiescing_ with SEQ_CST before spinning on inFlight_ == 0.
    volatile uint32_t    quiescing_ { 0u };
    volatile uint32_t    inFlight_ { 0u };
    volatile uint64_t    globalRetired_ { 0ull };
    volatile uint64_t    globalEmitted_ { 0ull };
    uint64_t             nowNs() const;
    uint64_t           (*clockFn_)() { nullptr };
    volatile uint64_t    slotOwnerToken_[GARNET_SDMA_MAX_SLOTS] {};
    volatile uint64_t    slotPubRptr_[GARNET_SDMA_MAX_SLOTS] {};
    volatile uint64_t    slotPubFence_[GARNET_SDMA_MAX_SLOTS] {};
};

} // namespace sdma_user
} // namespace amdgpu
