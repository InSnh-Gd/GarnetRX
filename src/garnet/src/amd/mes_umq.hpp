// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// MES 12.1 User-Mode Queue (UMQ) manager supporting up to two queues per
// session on a shared exclusive 4 KiB BAR2 doorbell page (pageIdx >= 1; BAR2
// Page 0 strictly forbidden), shared session process_context_addr, VMID-0 GART
// wptr/rptr mappings, and zero-MMIO sysmem ring-activity tracking.

#pragma once

#include <stdint.h>

#include "../GarnetNativeABI.h"
#include "../GarnetUserClientABI.h"
#include "amdgpu_gmc.h"
#include "amdgpu_mes.h"
#include "amdgpu_regs.h"
#include "amdgpu_vram.h"
#include "mes_umq_pure.h"

namespace amdgpu {
namespace mes_umq {

#ifdef KERNEL
inline constexpr kern_return_t kUmqKrNoResources  = kIOReturnNoResources;
inline constexpr kern_return_t kUmqKrNotPermitted = kIOReturnNotPermitted;
inline constexpr kern_return_t kUmqKrBusy         = kIOReturnBusy;
inline constexpr kern_return_t kUmqKrAborted      = kIOReturnAborted;
#else
inline constexpr kern_return_t kUmqKrNoResources  = static_cast<kern_return_t>(GARNET_UMQ_ERR_NO_RES);
inline constexpr kern_return_t kUmqKrNotPermitted = static_cast<kern_return_t>(GARNET_UMQ_ERR_NOT_PERM);
inline constexpr kern_return_t kUmqKrBusy         = static_cast<kern_return_t>(GARNET_UMQ_ERR_BUSY);
inline constexpr kern_return_t kUmqKrAborted      = static_cast<kern_return_t>(GARNET_UMQ_ERR_ABORTED);
#endif

// Optional hardware/test hooks (kernel submits MES_AddQueue / MES_RemoveQueue
// directly; host tests inject mocks to verify MES packets & teardown).
struct MesUmqHwOps {
    kern_return_t (*addQueue)(void *ctx, const MESAddQueueInput &in) { nullptr };
    kern_return_t (*resetQueue)(void *ctx, uint32_t queueType, uint32_t doorbellOffset,
                                uint64_t gangContextAddr) { nullptr };
    kern_return_t (*removeQueue)(void *ctx, uint32_t queueType, uint32_t pipeId,
                                 uint32_t queueId, uint32_t doorbellOffset,
                                 uint64_t gangContextAddr, uint32_t flags) { nullptr };
    kern_return_t (*gfxOffCtrl)(void *ctx, bool allow) { nullptr };
    void *ctx { nullptr };
};

// Optional VRAM lock hooks (never invoked while holding MesUmqManager::lock_).
struct MesUmqVramHooks {
    void (*lock)(void *ctx) { nullptr };
    void (*unlock)(void *ctx) { nullptr };
    void *ctx { nullptr };
};

// VMID-0 GART hooks for per-queue wptr/rptr page mappings (2 pages per global
// queue slot starting at baseMc; never invoked while holding MesUmqManager::lock_).
struct MesUmqGartHooks {
    kern_return_t (*mapPage)(void *ctx, uint64_t gartPageMc, uint64_t physPage) { nullptr };
    void          (*unmapPage)(void *ctx, uint64_t gartPageMc) { nullptr };
    void          *ctx { nullptr };
    uint64_t       baseMc { 0ull };
};

// Resolved, pinned sysmem backing for a queue's rptr/wptr writeback slots.
struct UmqControlBacking {
    uint64_t                 wptrPhysPage { 0ull };
    uint32_t                 wptrPageOff  { 0u };
    uint64_t                 rptrPhysPage { 0ull };
    uint32_t                 rptrPageOff  { 0u };
    const volatile uint32_t *rptrCpu      { nullptr };
    const volatile uint64_t *wptrCpu      { nullptr };
};

struct UmqSessionBacking {
    VRAMAllocation procCtx {};
    uint64_t       sessionToken    { 0ull };
    uint32_t       refCount        { 0u };
    bool           allocated       { false };
    bool           retainOnRelease { false };
};

struct UmqQueueBacking {
    VRAMAllocation           mqdGang {};          // 4 KiB MQD + 4 KiB gang_ctx = 8 KiB
    uint64_t                 mqdBar0Off     { 0ull };
    bool                     allocated { false };
    uint64_t                 wptrPhysPage   { 0ull };
    uint32_t                 wptrPageOff    { 0u };
    uint64_t                 rptrPhysPage   { 0ull };
    uint32_t                 rptrPageOff    { 0u };
    uint64_t                 wptrGartPageMc { 0ull };
    uint64_t                 rptrGartPageMc { 0ull };
    bool                     gartMapped     { false };
    const volatile uint32_t *rptrCpu        { nullptr };
    const volatile uint64_t *wptrCpu        { nullptr };
    uint64_t                 lastObservedWptr        { 0ull };
    uint64_t                 lastObservedComputeWptr { 0ull };
    uint64_t                 lastObservedGfxOffWptr  { 0ull };
    uint64_t                 s3QuiescedWptr          { 0ull };
    uint32_t                *s3SavedMqd              { nullptr };
    bool                     unmapUnconfirmed        { false }; // suspend could not prove the queue left MES
};

class MesUmqManager {
public:
    static constexpr uint32_t kGartPagesPerQueue = 2u;
    static constexpr uint64_t kTotalGartPages    =
        static_cast<uint64_t>(GARNET_UMQ_MAX_QUEUES) * kGartPagesPerQueue;
    static constexpr uint64_t kTotalGartBytes    = kTotalGartPages * GARNET_UMQ_PAGE_BYTES;

    MesUmqManager() = default;

    void setHwOps(const MesUmqHwOps &ops) { hwOps_ = ops; }
    void setVramHooks(const MesUmqVramHooks &hooks) { vramHooks_ = hooks; }
    void setGartHooks(const MesUmqGartHooks &hooks) { gartHooks_ = hooks; }
    void setSqTrapConfig(bool enabled, uint64_t trapHandlerVa) {
        sqTrapConfigured_ = true;
        sqTrapEnabled_    = enabled && (trapHandlerVa != 0ull);
        sqTrapHandlerVa_  = sqTrapEnabled_ ? trapHandlerVa : 0ull;
    }

    kern_return_t init(const DeviceContext &dev, const MESContext &mes);
    void shutdown(const DeviceContext &dev, GMCContext &gmc, MESContext &mes);

    bool isReady() const;
    bool isQuarantined() const;
    // Lock-free: the session table lock is held by the caller and must not nest lock_.
    bool sessionSlotTombstoned(uint32_t sessionSlot) const;
    uint32_t activeCount() const;
    bool hasQueue(uint64_t sessionToken, uint32_t queueId) const;
    bool sessionHasLeakedQueue(uint64_t sessionToken) const;
    bool findSessionByPasid(uint16_t pasid,
                            uint32_t *outSessionSlot,
                            uint64_t *outSessionToken,
                            bool *outAlreadyEvicted = nullptr) const;

    // Zero-MMIO sysmem check for IdleDpmGovernor / telemetry / GFXOFF idle timer:
    // returns true only when an active mapped UMQ has unconsumed ring dwords or
    // wptr movement. Each observer tracks its own wptr watermark so 250 ms IdleDPM
    // polls, compute-power polls, and 1000 ms GFXOFF idle checks never steal progress.
    // Pass consumeProgress=false to peek without consuming wptr advancement.
    bool anyQueueBusy(bool consumeProgress = true);
    bool anyComputeQueueBusy(bool consumeProgress = true);
    // Compute work is outstanding now. Leaves the progress marks of the busy checks alone.
    bool anyComputeQueuePending();
    // GFX queues only; shares anyQueueBusy()'s watermark, so poll it only while that poll is stopped.
    bool anyGfxQueueBusy(bool consumeProgress = true);
    bool anyQueueBusyForGfxOff(bool consumeProgress = true);

    kern_return_t createQueue(const DeviceContext &dev,
                              GMCContext &gmc,
                              MESContext &mes,
                              uint32_t sessionSlot,
                              uint64_t sessionToken,
                              uint32_t processId,
                              uint64_t rootPa,
                              const rdna4n_umq_create_in &in,
                              const UmqControlBacking &ctrl,
                              rdna4n_umq_create_out *out);

    kern_return_t destroyQueue(const DeviceContext &dev,
                               GMCContext &gmc,
                               MESContext &mes,
                               uint64_t sessionToken,
                               uint32_t queueId);

    // Resolves THIS session's exclusive 4 KiB BAR2 doorbell page (>= Page 1) for clientMemoryForType.
    // Fails closed if the session has no mapped UMQ or if offset/len fail BAR2 Page 0 guard.
    kern_return_t lookupSessionDoorbellPage(uint64_t sessionToken,
                                            uint64_t *outBar2ByteOffset,
                                            uint64_t *outBytes) const;

    // The session whose user queue holds the graphics engine without moving on for sampleMs, or 0.
    // Reads registers only: MES waits behind such a queue and answers nothing.
    uint64_t findStuckGfxSession(const DeviceContext &dev, uint32_t sampleMs,
                                 uint32_t *outVmid = nullptr);

    // Called from n1c_close() or UTCL2 fault isolation: unmaps every active UMQ of `sessionToken`
    // via MES_REMOVE_QUEUE (preceded by MES_RESET_QUEUE when `resetBeforeRemove` is set for a
    // fault-halted HQD), unmaps VMID-0 GART slots, and frees backing (including shared procCtx on
    // last queue). Returns true if all active queues were cleanly unmapped from MES/CP; false if
    // any MES reset/remove failed (caller MUST set mustLeak = true and retain PT/BOs).
    bool releaseSession(const DeviceContext &dev,
                        GMCContext &gmc,
                        MESContext &mes,
                        uint64_t sessionToken,
                        bool forceLeak = false,
                        bool preserveLeakRecord = false,
                        bool resetBeforeRemove = false);

    void s3Quiesce(const DeviceContext &dev, MESContext &mes);
    void s3Resume(const DeviceContext &dev, GMCContext &gmc, MESContext &mes);
    void quarantineOnHang();

    // Read-only paginated diagnostic snapshot of active, tombstoned, and
    // unmap-unconfirmed UMQ slots (zero MMIO, zero GART/VRAM hooks).
    void snapshotQueues(uint32_t startIndex, RDNA4UmqSnapshot *out) const;

    const GarnetUmqTable &tableState() const { return table_; }

private:
    static constexpr uint64_t kQueueVramBytes   = 2ull * GARNET_UMQ_PAGE_BYTES; // MQD + gang_ctx
    static constexpr uint64_t kProcCtxVramBytes = GARNET_UMQ_PAGE_BYTES;        // shared process_ctx

    kern_return_t callAddQueue(const DeviceContext &dev, MESContext &mes,
                               const MESAddQueueInput &in,
                               bool callerHoldsGfxOff = false);
    kern_return_t callResetQueue(const DeviceContext &dev, MESContext &mes,
                                 uint32_t queueType, uint32_t doorbellOffset,
                                 uint64_t gangContextAddr,
                                 bool callerHoldsGfxOff = false);
    kern_return_t callRemoveQueue(const DeviceContext &dev, MESContext &mes,
                                  uint32_t queueType, uint32_t doorbellOffset,
                                  uint64_t gangContextAddr, uint32_t flags = 0u,
                                  bool callerHoldsGfxOff = false);
    kern_return_t drainAndUnmapQueue(const DeviceContext &dev, MESContext &mes,
                                     uint32_t queueType, uint32_t doorbellOffset,
                                     uint64_t gangContextAddr, uint32_t ringSizeBytes,
                                     const UmqQueueBacking &qb, bool resetBeforeRemove);
    kern_return_t mapQueueGartPages(uint32_t globalSlot, uint64_t wptrPhys, uint64_t rptrPhys,
                                    uint64_t *outWptrPageMc, uint64_t *outRptrPageMc);
    void unmapQueueGartPages(uint64_t wptrPageMc, uint64_t rptrPageMc, bool retain);
    void syncActiveCountLocked();
    static constexpr uint32_t kGfxMask     = 1u << RDNA4N_UMQ_TYPE_GFX;
    static constexpr uint32_t kComputeMask = 1u << RDNA4N_UMQ_TYPE_COMPUTE;
    bool anyBusy(uint32_t typeMask, uint64_t UmqQueueBacking::*mark, bool consumeProgress);
    bool allocVramZeroed(const DeviceContext &dev, GMCContext &gmc, uint64_t bytes,
                         VRAMAllocation *outAlloc);
    void zeroVramRange(const DeviceContext &dev, const GMCContext &gmc,
                       const VRAMAllocation &a, uint64_t bytes);
    void populateMqdVramLocked(const DeviceContext &dev, const GMCContext &gmc,
                               const GarnetUmqEntry &entry, const UmqQueueBacking &b,
                               uint64_t initialPtr = 0ull);
    void freeVram(GMCContext &gmc, const VRAMAllocation &a, bool retain);
    void releaseSessionProcCtxLocked(uint32_t sessionSlot, bool retain,
                                     VRAMAllocation *outFreeAlloc, bool *outRetain);

    IOLock           *opLock_ { nullptr }; // Control-plane serializer (create/destroy/release/S3/shutdown)
    IOLock           *lock_   { nullptr }; // Leaf state lock (never held across HW/VRAM/GART calls)
    bool              inited_ { false };
    bool              sqTrapConfigured_ { false };
    bool              sqTrapEnabled_ { true };
    uint64_t          sqTrapHandlerVa_ { GARNET_UMQ_SQ_TRAP_TBA_VA };
    uint64_t          bar2Size_ { 0ull };
    volatile uint32_t activeCountAtomic_ { 0u };
    MesUmqHwOps       hwOps_ {};
    MesUmqVramHooks   vramHooks_ {};
    MesUmqGartHooks   gartHooks_ {};
    GarnetUmqTable    table_ {};
    UmqSessionBacking sessionBacking_[GARNET_UMQ_MAX_SESSIONS] {};
    uint64_t          leakedSessionToken_[GARNET_UMQ_MAX_SESSIONS] {};
    uint16_t          evictedPasid_[GARNET_UMQ_MAX_SESSIONS] {};
    UmqQueueBacking   queueBacking_[GARNET_UMQ_MAX_QUEUES] {};
    MESAddQueueInput  savedMesIn_[GARNET_UMQ_MAX_QUEUES] {};
    uint32_t          mqdScratch_[1024] {};
};

} // namespace mes_umq
} // namespace amdgpu
