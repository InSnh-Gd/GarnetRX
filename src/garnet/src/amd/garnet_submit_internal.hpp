// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_submit_internal.hpp: Shared internal state, ranked lock hierarchy,
// hot/cold BO & Session structures, transactional PtMem page-table allocator,
// and cross-TU declarations for the native GPU submission engine.
//
// Strict Lock Order (never invert; never wait on GPU under Ranks 1..3):
//   Rank 0: ScopedGfxOffGuard    (SmuSeq / DisallowGfxOff RPC — ALWAYS acquired
//                                 OUTSIDE Ranks 2..4 and NEVER on irqWorkLoop)
//   Rank 1: Session::lock        (per-session BO/VA/ctx/fence/execHint tables;
//                                 never nests another session's lock)
//   Rank 2: gSessionTableLock    (session open/close, slot allocation, WS identity)
//           -> gVramPoolLock     (VRAM pools, PT reserve blocks, budgets, deferred frees)
//           -> gVmidLock         (VMID pool, CONTEXTn programming, GART fence windows)
//   Rank 3: gRingLock            (GFX KGQ ring)   ||   gKcqRingLock (MEC KCQ ring)
//           || gSdmaLock         (independent sibling ring/DMA locks)
//   Rank 4: gHangLock, gTlbLock, gWaitLock (leaf locks; nothing acquired beneath)

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOReturn.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>

#include "../GarnetAccelLink.hpp"
#include "../GarnetAppKey.h"
#include "../GarnetNativeABI.h"
#include "../dcn/dcn.hpp"
#include "amdgpu_cp.h"
#include "amdgpu_gmc.h"
#include "amdgpu_init.h"
#include "amdgpu_log.h"
#include "amdgpu_mes.h"
#include "amdgpu_pm4.h"
#include "amdgpu_sdma.h"
#include "amdgpu_smu.h"
#include "amdgpu_vram.h"
#include "garnet_app_credit_pure.h"
#include "garnet_app_policy_pure.h"
#include "garnet_compute_power_pure.h"
#include "garnet_dma_mapper.h"
#include "garnet_hang_recovery_pure.h"
#include "garnet_irq_wait_pure.h"
#include "garnet_multisession_pure.h"
#include "garnet_native_boot_pure.h"
#include "garnet_s3_driver_pure.h"
#include "garnet_vram_slab.hpp"
#include "garnet_submit_pure.h"
#include "garnet_telemetry.hpp"
#include "garnet_telemetry_pure.h"
#include "garnet_timestamp_pure.h"
#include "garnet_vcn_device.h"
#include "garnet_ioaccel_res.hpp"
#include "mes_umq.hpp"
#include "native_buffer_pure.h"
#include "native_disp.h"
#include "native_hostimport_pure.h"
#include "native_open_policy_pure.h"
#include "native_s1b.h"
#include "native_s1c.h"
#include "ramtop_pure.h"
#include "rdna4_sparse_pt_pure.h"
#include "rdna4_vmid_pool.h"
#include "rebar_pure.h"
#include "sdma_dcc.h"
#include "sdma_gcr.h"
#include "sdma_user_ring.hpp"
#include "session_seqno_page_pure.h"
#include "sq_trap_pure.h"
#include "timeline_syncobj.hpp"
#include "utcl2_fault_pure.h"
#include "vram_pressure_pure.h"

namespace amdgpu {

using namespace rdna4native;
using namespace rdna4native::s1c;

constexpr uint32_t kArenaBlocks      = static_cast<uint32_t>(kPtCap / 16384u);
constexpr uint32_t kArenaBlockBytes  = 16384u;
constexpr uint32_t kArenaReserve     = kArenaBlocks * rdna4native::g2::kHwVmids;
constexpr uint32_t kMaxSessions      = rdna4native::g2::kMaxSessions;
constexpr uint32_t kExecHintEntries  = 4u;
constexpr uint32_t kMaxDeferredFrees = 256u;
constexpr uint32_t kSubmitStampRing  = 256u;
constexpr uint32_t kMaxS3EvictChunks = 1024u;
constexpr uint32_t kVideoIbSlots     = GARNET_VCN_IB_SLOTS;
constexpr uint32_t kVideoIbPages     = 13u;
constexpr uint32_t kVideoProbPages   = 1u;
constexpr uint32_t kVideoArenaPages  = kVideoIbPages + kVideoProbPages;

enum BoKind : uint8_t {
    kBoNone = 0u,
    kBoVis  = 1u,
    kBoHi   = 2u,
    kBoGtt  = 3u,
    kBoHost = 4u,
};

enum RelMode : uint32_t {
    kRelNormal  = 0u,
    kRelClosing = 1u,
    kRelLeak    = 2u,
};

// Hot/cold split BO metadata: first 32 bytes carry hot GemVa/Submit fields.
struct Bo {
    // --- Hot cacheline (32 B) ---
    uint8_t  kind       { kBoNone };
    uint8_t  uc         { 0u };
    uint8_t  dcc        { 0u };
    uint8_t  hro        { 0u };
    uint32_t mapCount   { 0u };
    uint64_t size       { 0ull };
    uint64_t mc         { 0ull };
    uint64_t flags      { 0ull };

    // --- Cold ownership & teardown metadata ---
    VRAMAllocation          vram {};
    IOMemoryDescriptor     *vmd  { nullptr };   // BAR0 sub-descriptor (visible VRAM)
    IOBufferMemoryDescriptor *gmd { nullptr };  // GTT backing descriptor
    IOMemoryDescriptor     *hmd  { nullptr };   // Wired host-import descriptor
    GarnetDmaMapping        dma  {};            // Persistent IODMACommand::kMapped IOVA owner
    uint64_t               *hpages { nullptr }; // Persistent IOVA (or phys) page array owned by dma
    uint32_t                pageCount  { 0u };
    uint8_t                 pinLeak     { 0u };
    uint8_t                 sysCounted  { 0u };
    uint8_t                 visCounted  { 0u };
    uint8_t                 budgeted    { 0u };
    uint8_t                 userMapped  { 0u };
    uint16_t                umqPinCount { 0u };
    uint64_t                sdmaFenceSeq { 0ull }; // Last SDMA job that writes its user fence here
    void                   *sharedVramBo { nullptr }; // Non-null when aliasing a refcounted GarnetSharedVramBo
};

struct DetachedSysMem {
    IOBufferMemoryDescriptor *gmd              { nullptr };
    IOMemoryDescriptor       *hmd              { nullptr };
    GarnetDmaMapping          dma              {};
    uint64_t                 *hpages           { nullptr };
    uint32_t                  pageCount        { 0u };
    uint64_t                  bytes            { 0ull };
    bool                      isHost           { false };
    uint32_t                  mode             { kRelNormal };
    void                     *sharedVramBo     { nullptr };
    bool                      sharedVramBoLeak { false };
};

struct DeferredVramFree {
    VRAMAllocation a {};
    bool           hi { false };
    uint64_t       retireGfxSeq { 0ull };
    uint64_t       retireKcqSeq { 0ull };
};

struct SubmitStampEntry {
    uint64_t seqno;
    uint64_t submitNs;
    uint32_t sessionSlot;
    uint32_t activeFlag;
};

struct S3EvictChunk {
    IOBufferMemoryDescriptor *md          { nullptr };
    uint64_t                  mc          { 0ull };
    uint64_t                  size        { 0ull };
    bool                      hi          { false };
    bool                      dcc         { false };
    uint8_t                   dccMaxBlock { kSDMA7DccMaxBlock256B };
};

struct Session {
    IOLock   *lock { nullptr };
    uint32_t  slot { 0u };
    uint32_t  id   { 0u };
    int32_t   ownerPid { 0 };
    bool      open     { false };
    bool      ws       { false };
    bool      isApp    { false };
    bool      poisoned { false };
    bool      faulted  { false };
    bool      guilty   { false };
    uint64_t  appKey   { 0ull };
    uint64_t  lastFaultAddr { 0ull };
    uint32_t  lastFaultProt { 0u };
    uint64_t  trapFaultCount { 0ull };   // Recoverable SQ-trap MEM_VIOL telemetry (atomic)
    uint64_t  sqTrapAbortedSeq { 0ull }; // One-shot aborted GFX fence for non-WS clients (Decision 8 exempts WS)

    // 4-level GFX12 page-table state (matches PtSnap/PtMem host-test boundary).
    uint16_t  blk[kArenaBlocks] {};
    uint32_t  nblk       { 0u };
    uint32_t  pagesInBlk { 4u };
    uint32_t  ptPages    { 0u };
    // Physical addresses of empty tables. [0, nPtSpare) can be reused. The nPtRetired entries
    // after them may still be cached by the GPU and wait for the TLB flush.
    uint64_t  ptSpare[rdna4native::s1c::kPtSpareMax] {};
    uint32_t  nPtSpare   { 0u };
    uint32_t  nPtRetired { 0u };
    uint64_t  rootPa     { 0ull };
    uint64_t  tlbSeq     { 1ull };
    uint32_t  boundVmid  { 0u };

    // Heap-allocated BO table + O(1) free-handle stack (handles 1..RDNA4N_MAX_BOS-1).
    uint8_t  *boUsed      { nullptr };
    Bo       *bo          { nullptr };
    uint16_t *boFreeStack { nullptr };
    uint32_t  boFreeTop   { 0u };
    uint32_t  boCount     { 0u };

    // Heap-allocated VA interval table + O(log N) sorted index + 4-entry MRU IB cache.
    VaEnt    *maps        { nullptr };
    uint16_t *vaOrder     { nullptr };
    uint32_t  vaCount     { 0u };
    uint32_t  vaFreeHint  { 0u };
    uint32_t  vaHighWater { 0u };
    uint32_t  execHint[kExecHintEntries] { kMaxMaps, kMaxMaps, kMaxMaps, kMaxMaps };
    uint32_t  execHintPos { 0u };
    VramLowVaTracker *lowVa { nullptr }; // Heap-allocated coalescing <4 GiB VA tracker (garnet-vram-slab)

    // Contexts & GART user-fence slots.
    uint8_t   ctxUsed[RDNA4N_MAX_CTX + 1u] {};
    FenceSlot fSlots[RDNA4N_FENCE_SLOTS] {};
    uint64_t  fWindowMc   { 0ull };

    // Per-session ring progress, VCN/SDMA state, and buffer-op IB page.
    uint64_t  lastGfxSeq  { 0ull };
    uint64_t  lastKcqSeq  { 0ull };
    uint64_t  lastSdmaSeq { 0ull };                          // highest seqno, for telemetry only
    uint64_t  sdmaSlotSeq[GARNET_SDMA_MAX_SLOTS] {};         // last unfinished job of each slot, 0 = none
    rdna4native::g2::GfxQosTracker gfxQos {};
    uint64_t  lastSdmaSubmitNs     { 0ull };
    uint64_t  lastSdmaAccountedSeq { 0ull };
    uint32_t  sdmaDirectSlotMask { 0u };
    uint32_t  sdmaDirectVmid     { 0u };
    GarnetUmqVaPinSet umqPins[GARNET_UMQ_MAX_QUEUES_PER_SESSION] {};
    uint64_t  lastVcnSeq  { 0ull };
    uint64_t  emittedVcn  { 0ull };
    uint64_t  vcnFaultSeq { 0ull };
    uint64_t  emittedJpeg  { 0ull };
    uint64_t  jpegFaultSeq { 0ull };
    uint32_t  vcnInstMask { 0u };
    garnet_vcn_ib_ring_t videoIbRing {};
    uint64_t  videoIbPa[kVideoIbSlots][kVideoIbPages] {};
    uint64_t  videoProbPa[kVideoIbSlots] {};
    uint32_t *videoIbScratch { nullptr };
    uint32_t  videoIbPrevUsedWords { 0u };
    uint32_t  videoIbPrevTailWord { 0u };
    bool      videoProbDirty { false };
    VRAMAllocation bufIbVram {};
    uint64_t  bufIbFlightSeq { 0ull };
    uint32_t  bufIbFlightId  { 0u };

    // Per-session memory & PRT accounting.
    uint64_t  visBytes    { 0ull };
    uint64_t  hiBytes     { 0ull };
    uint64_t  gttBytes    { 0ull };
    uint64_t  hostBytes   { 0ull };
    uint32_t  prtMaps     { 0u };
    uint64_t  prtPages    { 0ull };

    // Lock-free atomic GPU execution-time accounting (ns + mach_absolute_time).
    uint64_t  accumulatedGpuTimeNs { 0ull };
    uint64_t  lastSubmittedAbsTime { 0ull };

    // Per-session isolated 4 KiB read-only writeback seqno and timeline counter pages.
    IOBufferMemoryDescriptor  *seqnoMd        { nullptr };
    rdna4n_session_seqno_page *seqnoPage      { nullptr };
    IOBufferMemoryDescriptor  *timelineRoMd   { nullptr };
    rdna4n_timeline_ro_page_t *timelineRoPage { nullptr };
};

// ---- RAII lock helper ------------------------------------------------------
struct ScopedLock {
    IOLock *l { nullptr };
    explicit ScopedLock(IOLock *lk) : l(lk) { if (l) IOLockLock(l); }
    ~ScopedLock() { if (l) IOLockUnlock(l); }
    ScopedLock(const ScopedLock &) = delete;
    ScopedLock &operator=(const ScopedLock &) = delete;
};

// ---- Shared engine globals (defined in garnet_session_vm.cpp) --------------
extern IOLock          *gSessionTableLock;
extern IOLock          *gVramPoolLock;
extern IOLock          *gVmidLock;
extern IOLock          *gRingLock;
extern IOLock          *gKcqRingLock;
extern IOLock          *gSdmaLock;
extern IOLock          *gClearPtLock;
extern IOLock          *gHangLock;
extern IOLock          *gTlbLock;
extern IOLock          *gWaitLock;

extern BringupContext  *gCtx;
extern Session          gSess;                   // Slot 0 (static primary/WS slot)
extern Session         *gSlot[kMaxSessions];     // Slots 0..255
extern uint32_t         gNextSessionId;
extern uint32_t         gActiveSessions;
extern uint32_t         gWsSlot;

// Global PT arena reserve (must keep exact symbol names for PtSnap/PtMem host test).
extern VRAMAllocation   gPt[kArenaReserve];
extern uint16_t         gPtFree[kArenaReserve];
extern uint32_t         gPtN;
extern uint32_t         gPtFreeN;
extern uint64_t         gGlobalPrtMaps;

// VMID pool, UTCL2 quarantine table, & GART user-fence windows.
extern rdna4vmid::Pool                 gVmidPool;
extern rdna4utcl2::VmidQuarantineTable gUtcl2Quarantine;
extern uint64_t                        gFenceWinBaseMc;
extern uint64_t                        gUmqGartBaseMc;
extern uint64_t         gS3StageGartMc;
extern uint64_t         gS3DccVramGartMc;
extern uint64_t         gParkRootPa;
extern VRAMAllocation   gParkRootVram;
extern uint64_t         gSqTrapPagePa;
extern VRAMAllocation   gSqTrapPageVram;
extern volatile uint64_t gSqTrapAbortsTotal;

// Ring sequence counters, owner logs, and GPU time accounting.
extern uint64_t                     gWc;
extern uint64_t                     gGfxEmitted;
extern uint64_t                     gGfxRetired;
extern uint64_t                     gKcqEmitted;
extern uint64_t                     gKcqRetired;
extern uint64_t                     gGfxSubmitCount;
extern uint64_t                     gKcqSubmitCount;
extern uint64_t                     gKcqWaitCount;
extern uint64_t                     gKcqTimeoutCount;
extern uint64_t                     gKcqRecoverCount;
extern uint64_t                     gKcqRecoverFailCount;
extern rdna4native::g2::OwnerLog    gOwners;
extern rdna4native::g2::OwnerLog    gKcqOwners;
extern garnet_telem::RingAcctState  gGfxAcct;
extern garnet_telem::RingAcctState  gKcqAcct;
extern SubmitStampEntry             gSubmitStamps[kSubmitStampRing];
extern uint64_t                     gGpuTotalBusyNs;
extern uint64_t                     gGpuBusyWindowStartNs;
extern uint64_t                     gGpuBusyWindowNs;

// Global VRAM/sysmem/app budgets & deferred free queue.
extern uint64_t          gSysHeldBytes;
extern uint64_t          gSysPendingBytes;
extern uint64_t          gAppVramHeld;
extern uint64_t          gAppVisHeld;
extern uint32_t          gLiveUserBar0Mmaps;
extern DeferredVramFree  gDeferredFrees[kMaxDeferredFrees];
extern uint32_t          gDeferredFreeCount;

// Latched PCI BARs, DRAM top, and boot-arg feature switches.
extern PciBar            gPciBars[kMaxPciBars];
extern uint32_t          gPciBarCount;
extern bool              gBar0Conflict;
extern uint64_t          gHostDramTop;

// S3 / Runtime PM suspend barrier & wake callback.
extern garnets3::SuspendBarrier gPmBarrier;
extern N1cPmWakeFn              gPmWakeFn;
extern void                    *gPmWakeCtx;
IOReturn                        n1c_pm_wait_for_open();
void                            n1c_pm_wake_waiters();
extern S3EvictChunk            *gS3Evict;
extern uint32_t                 gS3EvictCap;
extern uint32_t                 gS3EvictCount;
extern uint64_t                 gS3EvictBytes;

// Hang / G1 / G2 / G5 state.
struct G2ResetCounters {
    uint64_t attempts   { 0ull };
    uint64_t ok         { 0ull };
    uint64_t failReset  { 0ull };
    uint64_t failMap    { 0ull };
    uint64_t failProbe  { 0ull };
};

struct KcqResetCounters {
    uint64_t attempts   { 0ull };
    uint64_t ok         { 0ull };
    uint64_t failRemove { 0ull };
    uint64_t failMap    { 0ull };
    uint64_t failProbe  { 0ull };
};

struct G5CreditState {
    uint64_t lastWsNs               { 0ull };
    uint64_t since[kMaxSessions]    {};
    uint32_t creditK                { 1u };
};

extern Hang             gHang;
extern Hang             gKcqHang;
extern uint64_t         gKcqLastWsSeq;
extern G2ResetCounters  gG2Stat;
extern KcqResetCounters gKcqResetStat;
extern rdna4native::g2::ResetImpact gResetImpact; // guarded by gHangLock
extern G5CreditState    gG5State;
extern uint32_t         gWsSessId;

bool multi_on();

// IRQ wait state.
extern volatile uint64_t gIrqEpoch;
extern uint32_t          gIrqWaitLatch;
extern uint32_t          gDccLatch;
extern uint32_t          gHugePageLatch;
extern uint32_t          gPtShadowLatch;
extern uint32_t          gAsyncComputeLatch;
extern uint32_t          gMultiLatch;
extern uint32_t          gG1Latch;
extern uint32_t          gSqTrapLatch;

// ---- Inline helpers --------------------------------------------------------
static inline uint64_t n1c_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

static inline uint64_t pa_of_mc(uint64_t mc) {
    return gCtx->gmc.vram_base_offset + (mc - gCtx->gmc.vram_start);
}

static inline bool n1c_dcc_on() {
    uint32_t v = __atomic_load_n(&gDccLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-dcc", &arg, sizeof(arg));
        v = dcc_boot_enabled(present, arg) ? rdna4latch::kLatchOn : rdna4latch::kLatchOff;
        __atomic_store_n(&gDccLatch, v, __ATOMIC_RELEASE);
    }
    return v == rdna4latch::kLatchOn;
}

static inline bool n1c_hugepage_on() {
    uint32_t v = __atomic_load_n(&gHugePageLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-hugepage", &arg, sizeof(arg));
        v = hugepage_boot_enabled(present, arg) ? rdna4latch::kLatchOn : rdna4latch::kLatchOff;
        __atomic_store_n(&gHugePageLatch, v, __ATOMIC_RELEASE);
    }
    return v == rdna4latch::kLatchOn;
}

static inline bool n1c_pt_shadow_on() {
    uint32_t v = __atomic_load_n(&gPtShadowLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-pt-shadow", &arg, sizeof(arg));
        v = pt_shadow_boot_enabled(present, arg) ? rdna4latch::kLatchOn : rdna4latch::kLatchOff;
        __atomic_store_n(&gPtShadowLatch, v, __ATOMIC_RELEASE);
    }
    return v == rdna4latch::kLatchOn;
}

static inline bool n1c_sq_trap_on() {
    uint32_t v = __atomic_load_n(&gSqTrapLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-sq-trap", &arg, sizeof(arg));
        v = garnet_sq_trap::sq_trap_boot_enabled(present, arg)
                ? rdna4latch::kLatchOn
                : rdna4latch::kLatchOff;
        __atomic_store_n(&gSqTrapLatch, v, __ATOMIC_RELEASE);
    }
    return v == rdna4latch::kLatchOn;
}

static inline bool n1c_async_compute_on() {
    uint32_t v = __atomic_load_n(&gAsyncComputeLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-async-compute", &arg, sizeof(arg));
        v = async_compute_boot_enabled(present, arg) ? rdna4latch::kLatchOn : rdna4latch::kLatchOff;
        __atomic_store_n(&gAsyncComputeLatch, v, __ATOMIC_RELEASE);
    }
    return gCtx != nullptr && async_compute_active(gCtx->kcqMapped, gCtx->kcqTestPassed, v == rdna4latch::kLatchOn);
}

// RAII barrier guard for user-client entries: transparently wakes Runtime PM
// if suspended, waits cleanly across S3 suspend/resume so live userspace
// callers (WindowServer/RADV) do not receive spurious ENXIO/OOM mid-sleep,
// and fails closed immediately when Quarantined or signal-interrupted.
struct ScopedPmAccess {
    bool     entered { false };
    IOReturn status  { kIOReturnSuccess };

    ScopedPmAccess() {
        constexpr uint32_t kMaxS3WaitSlices = 60u; // 30 s awake time (mach_absolute_time pauses in S3)
        bool triedRunPmWake = false;
        for (uint32_t slice = 0u; slice < kMaxS3WaitSlices; ++slice) {
            if (gPmBarrier.try_enter()) {
                entered = true;
                status = kIOReturnSuccess;
                return;
            }
            const auto phase = gPmBarrier.phase();
            if (phase == garnets3::BarrierPhase::Quarantined) {
                status = kIOReturnAborted;
                return;
            }
            if (phase == garnets3::BarrierPhase::Suspended && !triedRunPmWake) {
                triedRunPmWake = true;
                N1cPmWakeFn fn = __atomic_load_n(&gPmWakeFn, __ATOMIC_ACQUIRE);
                void *ctx = __atomic_load_n(&gPmWakeCtx, __ATOMIC_ACQUIRE);
                if (fn != nullptr) {
                    const IOReturn wrc = fn(ctx);
                    if (wrc != kIOReturnSuccess) {
                        status = wrc;
                        return;
                    }
                    if (gPmBarrier.try_enter()) {
                        entered = true;
                        status = kIOReturnSuccess;
                        return;
                    }
                }
            }
            const IOReturn wrc = n1c_pm_wait_for_open();
            if (wrc != kIOReturnSuccess) {
                status = wrc;
                return;
            }
        }
        status = (gPmBarrier.phase() == garnets3::BarrierPhase::Quarantined)
                     ? kIOReturnAborted
                     : kIOReturnNotReady;
    }

    ~ScopedPmAccess() {
        if (entered) gPmBarrier.leave();
    }

    ScopedPmAccess(const ScopedPmAccess &) = delete;
    ScopedPmAccess &operator=(const ScopedPmAccess &) = delete;
};

// ---- Production PtSnap/PtMem (extracted verbatim by test-native-ptmem-production.py) ----
struct PtSnap {
    uint32_t nblk;
    uint32_t pagesInBlk;
    uint32_t ptPages;
    uint32_t nPtSpare;
};

struct PtMem {
    Session *s;
    uint32_t lastRollbackReturned { 0u };
    uint32_t lastRollbackSpares   { 0u };
    bool     mayRetire            { false }; // the caller settles retired tables after its flush
    mutable bool dirtyWc          { false };
    mutable uint64_t  mruBasePa[4] { 0ull, 0ull, 0ull, 0ull };
    mutable uint64_t *mruData[4]   { nullptr, nullptr, nullptr, nullptr };
    mutable uint32_t  mruNext      { 0u };

    ~PtMem() {
        if (dirtyWc) storeFence();
    }

    void invalidate_mru() const {
        for (uint32_t i = 0u; i < 4u; ++i) {
            mruBasePa[i] = 0ull;
            mruData[i]   = nullptr;
        }
        mruNext = 0u;
    }

    uint64_t *lookup_shadow_page(uint64_t pa) const {
        if ((pa & (kPage - 1ull)) != 0ull) return nullptr;
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (mruData[i] != nullptr &&
                pa >= mruBasePa[i] &&
                (pa - mruBasePa[i]) < kArenaBlockBytes) {
                const uint32_t pg = static_cast<uint32_t>((pa - mruBasePa[i]) >> kPageShift);
                return mruData[i] + static_cast<size_t>(pg) * kPtShadowEntriesPerPage;
            }
        }
        PtShadowPool *const sh = pt_shadow_active();
        if (!sh) return nullptr;
        uint64_t basePa = 0ull;
        uint64_t *const blkData = sh->find_block(pa, &basePa);
        if (!blkData) return nullptr;
        mruBasePa[mruNext] = basePa;
        mruData[mruNext]   = blkData;
        mruNext = (mruNext + 1u) & 3u;
        const uint32_t pg = static_cast<uint32_t>((pa - basePa) >> kPageShift);
        return blkData + static_cast<size_t>(pg) * kPtShadowEntriesPerPage;
    }

    PtSnap snapshot() const {
        return PtSnap{ s->nblk, s->pagesInBlk, s->ptPages, s->nPtSpare };
    }

    uint64_t rd(uint64_t pa, uint32_t idx) const {
        if (!gCtx || !gCtx->dev || pa < gCtx->gmc.vram_base_offset) return 0ull;
        if (idx >= kPtShadowEntriesPerPage) return 0ull;
        const uint64_t off = (pa - gCtx->gmc.vram_base_offset) + static_cast<uint64_t>(idx) * 8ull;
        if (!bar0_range_ok(*gCtx->dev, off, 8ull)) return 0ull;
        if (const uint64_t *page = lookup_shadow_page(pa)) {
            if (PtShadowPool *sh = pt_shadow_active()) ++sh->rdHits;
            return page[idx];
        }
        if (dirtyWc) {
            storeFence();
            dirtyWc = false;
        }
        if (PtShadowPool *sh = pt_shadow_active()) ++sh->rdFallbacks;
        return RBAR0_64(*gCtx->dev, off);
    }

    void wr(uint64_t pa, uint32_t idx, uint64_t v) {
        if (!gCtx || !gCtx->dev || pa < gCtx->gmc.vram_base_offset) return;
        if (idx >= kPtShadowEntriesPerPage) return;
        const uint64_t off = (pa - gCtx->gmc.vram_base_offset) + static_cast<uint64_t>(idx) * 8ull;
        if (!bar0_range_ok(*gCtx->dev, off, 8ull)) return;
        if (uint64_t *page = lookup_shadow_page(pa)) {
            page[idx] = v;
            if (PtShadowPool *sh = pt_shadow_active()) ++sh->wrMirrored;
        }
        WBAR0_64_WC(*gCtx->dev, off, v);
        dirtyWc = true;
    }

    // The table is known to be empty from its shadow only: reading 512 entries over BAR0 is too slow.
    bool retire_table(uint64_t pa) {
        if (!mayRetire || !s || s->nPtSpare + s->nPtRetired >= kPtSpareMax) return false;
        const uint64_t *const page = lookup_shadow_page(pa);
        if (!page) return false;
        for (uint32_t i = 0u; i < kPtShadowEntriesPerPage; ++i) {
            if (page[i] != 0ull) return false;
        }
        s->ptSpare[s->nPtSpare + s->nPtRetired++] = pa;
        return true;
    }

    // After a failed flush the tables stay out of use until the session ends.
    static void settle_retired(Session *s, bool flushed) {
        if (flushed) s->nPtSpare += s->nPtRetired;
        s->nPtRetired = 0u;
    }

    uint64_t alloc_page() {
        if (!s || !gCtx || !gCtx->dev) return 0ull;
        // A spare table is already empty and already counted in ptPages.
        if (s->nPtSpare > 0u && s->nPtRetired == 0u) return s->ptSpare[--s->nPtSpare];
        if (static_cast<uint64_t>(s->ptPages) * kPage >= kPtCap) return 0ull;

        PtShadowPool *const sh = pt_shadow_active();
        if (s->pagesInBlk >= 4u) {
            if (s->nblk >= kArenaBlocks) return 0ull;
            uint16_t bIdx = 0u;
            if (gPtFreeN > 0u) {
                bIdx = gPtFree[--gPtFreeN];
                if (sh) {
                    (void)sh->ensure_slot(bIdx, pa_of_mc(gPt[bIdx].gpu_va));
                }
            } else {
                if (gPtN >= kArenaReserve) return 0ull;
                const uint64_t globalUsed = static_cast<uint64_t>(gPtN) * kArenaBlockBytes;
                if (!pt_global_ok(globalUsed, kArenaBlockBytes,
                                  gCtx->gmc.vram_alloc.size(),
                                  gCtx->gmc.vram_alloc.bytes_free())) {
                    return 0ull;
                }
                VRAMAllocation a {};
                if (!gCtx->gmc.vram_alloc.alloc(kArenaBlockBytes, kArenaBlockBytes, &a)) {
                    return 0ull;
                }
                const uint64_t vramOff = a.gpu_va - gCtx->gmc.vram_start;
                if (!bar0_range_ok(*gCtx->dev, vramOff, kArenaBlockBytes)) {
                    gCtx->gmc.vram_alloc.free(a);
                    return 0ull;
                }
                bIdx = static_cast<uint16_t>(gPtN);
                gPt[gPtN++] = a;
                if (sh) {
                    (void)sh->ensure_slot(bIdx, pa_of_mc(a.gpu_va));
                }
                telemetry_v2_sync_vram(gCtx);
            }
            s->blk[s->nblk++] = bIdx;
            s->pagesInBlk = 0u;
        }

        const uint16_t curBlk = s->blk[s->nblk - 1u];
        const uint32_t pageIdx = s->pagesInBlk;
        const uint64_t pageMc = gPt[curBlk].gpu_va + static_cast<uint64_t>(pageIdx) * kPage;
        const uint64_t vramOff = pageMc - gCtx->gmc.vram_start;
        if (!bar0_range_ok(*gCtx->dev, vramOff, kPage)) return 0ull;
        bar0_memset_vram(*gCtx->dev, vramOff, 0u, kPage);
        const uint64_t pagePa = pa_of_mc(pageMc);
        if (sh) {
            sh->zero_page(curBlk, pageIdx, pagePa);
        }
        ++s->pagesInBlk;
        ++s->ptPages;
        return pagePa;
    }

    bool is_new_page(const PtSnap &snap, uint64_t pa) const {
        if (!s || !gCtx) return false;
        for (uint32_t i = s->nPtSpare; i < snap.nPtSpare; ++i) {
            if (s->ptSpare[i] == pa) return true;
        }
        if (snap.nblk > 0u && snap.pagesInBlk < 4u) {
            const uint64_t basePa = pa_of_mc(gPt[s->blk[snap.nblk - 1u]].gpu_va);
            const uint64_t tailStart = basePa + static_cast<uint64_t>(snap.pagesInBlk) * kPage;
            const uint64_t tailEnd = basePa + kArenaBlockBytes;
            if (pa >= tailStart && pa < tailEnd) return true;
        }
        for (uint32_t i = snap.nblk; i < s->nblk; ++i) {
            const uint64_t basePa = pa_of_mc(gPt[s->blk[i]].gpu_va);
            if (pa >= basePa && pa < basePa + kArenaBlockBytes) return true;
        }
        return false;
    }

    void rollback(const PtSnap &snap, uint64_t rootPa, uint64_t va, uint64_t pages) {
        if (!s || !gCtx || !gCtx->dev) return;
        // 1. Detach any PDE in [va, va + pages * kPage) pointing into newly allocated pages.
        //    If a newly allocated PTB at level 2 came from splitting a 2 MiB huge page,
        //    reconstruct and restore the original huge leaf from child PTE[0].
        if (rootPa != 0ull && pages > 0ull) {
            for (uint64_t p = 0ull; p < pages;) {
                const uint64_t v = va + p * kPage;
                uint64_t tbl = rootPa;
                const uint32_t idx[3] = { idx_pdb2(v), idx_pdb1(v), idx_pdb0(v) };
                for (uint32_t lvl = 0u; lvl < 3u; ++lvl) {
                    const uint64_t e = rd(tbl, idx[lvl]);
                    if (!entry_valid(e) || entry_is_leaf(e)) break;
                    const uint64_t childPa = entry_pa(e);
                    if (is_new_page(snap, childPa)) {
                        uint64_t restore = 0ull;
                        if (lvl == 2u) {
                            const uint64_t pte0 = rd(childPa, 0u);
                            if (entry_valid(pte0) && entry_is_leaf(pte0) &&
                                (entry_pa(pte0) & (kHuge2mBytes - 1ull)) == 0ull) {
                                restore = pte_encode_huge2m(entry_pa(pte0), pte0);
                            }
                        }
                        wr(tbl, idx[lvl], restore);
                        break;
                    }
                    tbl = childPa;
                }
                uint64_t run = 512ull - idx_ptb(v);
                if (run > pages - p) run = pages - p;
                p += run;
            }
        }
        // 2. Scrub any tail pages used inside the pre-existing last block.
        if (snap.nblk > 0u && snap.pagesInBlk < 4u) {
            const uint32_t endPg = (s->nblk > snap.nblk) ? 4u : s->pagesInBlk;
            const uint64_t blkMc = gPt[s->blk[snap.nblk - 1u]].gpu_va;
            for (uint32_t pg = snap.pagesInBlk; pg < endPg; ++pg) {
                const uint64_t pa = pa_of_mc(blkMc + static_cast<uint64_t>(pg) * kPage);
                for (uint32_t e = 0u; e < 512u; e++) wr(pa, e, 0ull);
            }
        }
        // Reused spare tables go back empty. finish_rollback() drops them if the flush fails.
        lastRollbackSpares = snap.nPtSpare - s->nPtSpare;
        for (uint32_t i = s->nPtSpare; i < snap.nPtSpare; ++i) {
            for (uint32_t e = 0u; e < 512u; e++) wr(s->ptSpare[i], e, 0ull);
        }
        s->nPtSpare = snap.nPtSpare;
        // 3. Return every wholly new 16 KiB block to gPtFree (recording count for quarantine_rollback).
        lastRollbackReturned = 0u;
        while (s->nblk > snap.nblk) {
            const uint16_t bIdx = s->blk[--s->nblk];
            if (gPtFreeN < kArenaReserve) {
                gPtFree[gPtFreeN++] = bIdx;
                ++lastRollbackReturned;
            }
        }
        s->pagesInBlk = snap.pagesInBlk;
        s->ptPages = snap.ptPages;
        invalidate_mru();
        storeFence();
        dirtyWc = false;
    }

    // If a subsequent TLB invalidation fails, pop the blocks just returned to gPtFree
    // so no other session can reuse potentially stale hardware-cached page tables.
    void quarantine_rollback() {
        invalidate_mru();
        PtShadowPool *const sh = pt_shadow_active();
        while (lastRollbackReturned > 0u && gPtFreeN > 0u) {
            --gPtFreeN;
            if (sh) sh->release_slot(gPtFree[gPtFreeN]);
            --lastRollbackReturned;
        }
    }

    // Call right after a failed transaction, before gVramPoolLock is dropped. Takes the blocks
    // that rollback() returned off gPtFree again, so nobody can reuse them before the TLB flush.
    // s->blk[] still lists them past nblk; the caller keeps s->lock until finish_rollback().
    void hold_rollback() {
        if (lastRollbackReturned > gPtFreeN) lastRollbackReturned = gPtFreeN;
        gPtFreeN -= lastRollbackReturned;
    }

    // Call with gVramPoolLock held again once the flush was tried. After a failed flush neither
    // the held blocks nor the detached tail pages of the session's last block are used again.
    void finish_rollback(bool flushed) {
        if (!s) return;
        for (uint32_t i = 0u; i < lastRollbackReturned; ++i) {
            gPtFree[gPtFreeN++] = s->blk[s->nblk + i];
        }
        if (flushed) {
            lastRollbackReturned = 0u;
            lastRollbackSpares = 0u;
            return;
        }
        s->nPtSpare -= lastRollbackSpares;
        lastRollbackSpares = 0u;
        quarantine_rollback();
        s->pagesInBlk = 4u;
    }
};

// Return a session's page-table blocks (end marker for test-native-ptmem-production.py).

// ---- Cross-TU internal helpers ---------------------------------------------

// Session & VM (garnet_session_vm.cpp)
bool     n1c_ensure_locks();
bool     n1c_kill_switch();
void     n1c_set_kill_switch(bool on);
Session *session_acquire(const N1cRef &ref); // acquires Session::lock on match (caller unlocks)
void     session_invalidate_exec_hints(Session *s);
void     session_sync_prt(Session *s);
uint32_t session_alloc_bo_handle(Session *s);
void     session_free_bo_handle(Session *s, uint32_t handle);
bool     session_exec_covered_mru(Session *s, uint64_t start, uint32_t bytes);

uint64_t host_physmem_bytes();
uint64_t host_cap_now();
void     pt_release_session_blocks(Session *s, bool leak);
IOReturn ctx_prepare_vmid_locked(uint32_t vmid, uint64_t rootPa);
IOReturn program_root_locked(uint32_t vmid, uint64_t rootPa);
IOReturn flush_vmid_locked(uint32_t vmid);
IOReturn flush_vmid0_locked();
IOReturn flush_vmid(uint32_t vmid);
IOReturn flush_vmid0();
IOReturn flush_mes_vmids();
IOReturn gart_write_ptes(uint64_t gartMc, const uint64_t *physPages, uint32_t pageCount);
IOReturn gart_write_pte(uint64_t gartMc, uint64_t physPage);
void     gart_clear_fence_slots_for_bo(Session *s, uint32_t handle);
void     gart_reset_all_fence_slots(Session *s);
IOReturn session_flush_if_bound(Session *s);
// After a failed page-table transaction and mem.hold_rollback(): flush, then free or quarantine
// the blocks. Needs s->lock; takes Rank 0, gVmidLock, gTlbLock, then gVramPoolLock, none nested
// under gVramPoolLock.
void     session_settle_rollback(Session *s, PtMem &mem);
IOReturn vmid_bind_for_submit(Session *s, uint32_t *outVmid);
void     vmid_end_submit(Session *s, uint32_t vmid);
void     fault_snap_awake(uint32_t *statusLo, uint32_t *statusHi, uint64_t *addr);
void     fault_snap(uint32_t *statusLo, uint32_t *statusHi, uint64_t *addr);

// VRAM & BO allocator (garnet_vram_alloc.cpp)
void     deferred_frees_drain_locked(uint64_t gfxRetired, uint64_t kcqRetired);
void     vram_reclaim_or_defer(const VRAMAllocation &a, bool hi, uint64_t gfxSeq, uint64_t kcqSeq,
                               bool needWaitForInv);
void     bo_detach_sysmem(Bo &b, DetachedSysMem *out);
void     detached_sys_release(DetachedSysMem &d, uint32_t mode);
void     bo_release_locked(Session *s, uint32_t handle, uint32_t mode, DetachedSysMem *detachedOut);
void     session_release_all_bos(Session *s, uint32_t mode,
                                 DetachedSysMem **outDetachedList = nullptr,
                                 uint32_t *outDetachedCount = nullptr,
                                 uint32_t *outDetachedCap = nullptr);
void     detached_sys_release_list(DetachedSysMem *list, uint32_t count, uint32_t cap);
void     s3_evict_discard_locked();

// GFX ring & waits (garnet_ring_gfx.cpp)
volatile uint64_t *gfx_seq_slot();
volatile uint64_t *kcq_seq_slot();
uint64_t gfx_seq_read();
uint64_t kcq_seq_read();
IOReturn ring_put_locked(const uint32_t *dw, uint32_t n);
IOReturn ring_submit(Session *s, uint32_t vmid, const uint64_t *ibVa, const uint32_t *ibBytes,
                     uint32_t nIbs, bool hasFence, uint64_t fenceAddr, uint64_t *outSeq);
IOReturn ring_submit_timeline(Session *s, uint32_t vmid, const uint64_t *ibVa, const uint32_t *ibBytes,
                              uint32_t nIbs, bool hasFence, uint64_t fenceAddr,
                              const timeline::GpuTimelineOp *waits, uint32_t nWaits,
                              const timeline::GpuTimelineOp *sigs, uint32_t nSigs,
                              uint64_t *outSeq);
IOReturn ring_submit_kernel(uint32_t vmid, uint64_t ibVa, uint32_t ibBytes, uint64_t *outSeq);
// A non-zero drainDeadlineNs keeps waiting past timeoutNs while the rings make progress.
// True while GFX, compute or SDMA work of this session has not finished. Needs s->lock.
bool     session_work_pending(Session *s);
IOReturn own_wait(Session *s, uint64_t timeoutNs, uint64_t drainDeadlineNs = 0ull);
IOReturn wait_gfx_seq(uint64_t target, uint64_t timeoutNs, uint64_t *outRetired,
                      const bool *abortFlag = nullptr);
uint64_t n1c_busy_drain_deadline();
IOReturn ring_drain(bool compute, uint64_t target, uint64_t deadlineNs, bool suspending = false);
void     account_retired_gfx(uint64_t retiredSeq, uint64_t nowNs);
void     account_retired_kcq(uint64_t retiredSeq, uint64_t nowNs);
void     ring_note_submit_stamp(uint64_t seqno, uint32_t slot, uint64_t nowNs);

// Compute KCQ ring (garnet_ring_compute.cpp)
void     kcq_s3_reset_state_locked();
uint64_t n1c_compute_hang_ns();
uint64_t kcq_hang_threshold_ns(uint64_t retired);
uint64_t gfx_hang_threshold_ns(uint64_t retired);
IOReturn kcq_ring_put_locked(const uint32_t *dw, uint32_t n);
IOReturn kcq_submit(Session *s, uint32_t vmid, const uint64_t *ibVa, const uint32_t *ibBytes,
                    uint32_t nIbs, bool hasFence, uint64_t fenceAddr, uint64_t *outTaggedSeq);
IOReturn kcq_submit_timeline(Session *s, uint32_t vmid, const uint64_t *ibVa, const uint32_t *ibBytes,
                             uint32_t nIbs, bool hasFence, uint64_t fenceAddr,
                             const timeline::GpuTimelineOp *waits, uint32_t nWaits,
                             const timeline::GpuTimelineOp *sigs, uint32_t nSigs,
                             uint64_t *outTaggedSeq);
IOReturn kcq_wait(uint64_t rawTarget, uint64_t timeoutNs, uint64_t *outRetired,
                  const bool *abortFlag = nullptr);
IOReturn kcq_recover(const char *why, uint32_t suspectSlot, uint32_t suspectId);

// Buffer ops & GPU zeroing (garnet_buffer_ops.cpp)
IOReturn bo_zero_sdma_unlocked(uint64_t mc, uint64_t bytes);
IOReturn bo_zero_gfx_pt_unlocked(uint64_t mc, uint64_t bytes, bool dcc = true);
IOReturn bo_gpu_gl2_inv_async(uint64_t *seqOut = nullptr);
void     n1c_s3_rezero_sdma_src(BringupContext &ctx);

// Hang detection & G1/G2 recovery (garnet_hang_recovery.cpp)
constexpr uint32_t kRestartRingGfx   = 0u;
constexpr uint32_t kRestartRingKcq   = 1u;
constexpr uint32_t kRestartRingLatch = 2u;

typedef void (*GpuRestartNotifyFn)(void *ctx, uint32_t ringKind, uint32_t guiltyPid, const char *reason);
// ctx must be an OSObject or null: it is retained while the callback runs.
void     n1c_set_gpu_restart_callback(GpuRestartNotifyFn fn, void *ctx);
void     n1c_notify_gpu_restart(uint32_t ringKind, uint32_t guiltyPid, const char *reason);

void     hang_log(const char *tag, uint64_t emitted, uint64_t retired);
void     hang_log_gpu_state(const char *why);
bool     evict_hung_user_queue(const char *why, uint32_t sampleMs);
void     hang_announce(const char *why);
IOReturn hang_poll();
uint64_t recovery_budget_used_now();
void     recovery_budget_charge_now();
IOReturn hang_from_wait(uint32_t ringKind, uint32_t suspectSlot, uint32_t suspectId, const char *why);
IOReturn g2_recover(const char *why, uint32_t suspectSlot, uint32_t suspectId);
IOReturn gpu_gate(Session *s);
void     n1c_utcl2_init();
void     n1c_utcl2_shutdown();

// App policy & G4/G5 scheduler (garnet_app_policy.cpp)
bool     apps_on();
bool     allowlist_strict_on();
uint64_t app_vram_cap_bytes_for(uint64_t visPool, uint64_t hiPool,
                                uint64_t visibleVram, uint64_t realVram);
uint64_t app_vram_cap_bytes();
uint64_t app_vis_cap_bytes();
bool     app_budget_take(Session *s, uint64_t bytes, bool vis);
void     app_budget_drop(Session *s, uint64_t bytes, bool vis);
bool     g5_on();
bool     g5_credit_check(Session *s, uint64_t nowNs);
void     g5_note_ws_submit(uint64_t nowNs);

// User-space SDMA transfer ring, timeline syncobj, and seqno page state
extern sdma_user::SdmaUserRingManager        gSdmaUserRings;
extern timeline::TimelineSyncobjManager      gTimelineMgr;
extern mes_umq::MesUmqManager                gMesUmq;
extern rdna4n_session_seqno_page            *gSeqnoPages[kMaxSessions];
extern uint32_t                              gVramPressureLevel;
extern rdna4native::s1c::HdpInvTracker       gHdpInvTracker;

inline uint64_t make_session_token(const N1cRef &ref) {
    return (static_cast<uint64_t>(ref.slot) << 32) | static_cast<uint64_t>(ref.id);
}

void     n1c_hdp_invalidate_ring(uint32_t ringIdx, uint64_t retired);
void     n1c_hdp_invalidate_all(uint64_t gfxRet, uint64_t kcqRet,
                                uint64_t sdmaRet, uint64_t vcnRet);
void     n1c_session_seqno_publish_locked(Session *s);
void     n1c_session_seqno_publish_all_irq_locked();
void     n1c_timeline_init(BringupContext &ctx);
void     n1c_timeline_shutdown(BringupContext &ctx);
void     n1c_timeline_s3_quiesce();
void     n1c_timeline_s3_resume();
kern_return_t n1c_dispatch_timeline_hw_job(void *ctx,
                                           const timeline::TimelineHardwareSubmit &job,
                                           uint64_t *outSeqno);

void     n1c_sdma_user_init(BringupContext &ctx);
void     n1c_sdma_user_shutdown(BringupContext &ctx);
IOReturn n1c_sdma_user_s3_quiesce(BringupContext &ctx, uint64_t timeoutUs);
IOReturn n1c_sdma_user_s3_resume(BringupContext &ctx);
IOReturn n1c_sdma_query(const N1cRef &ref, rdna4n_sdma_query_out *out);
IOReturn n1c_sdma_ring_alloc(const N1cRef &ref, const rdna4n_sdma_ring_alloc_in *in,
                             rdna4n_sdma_ring_alloc_out *out);
IOReturn n1c_sdma_ring_free(const N1cRef &ref, uint32_t slotIndex);
IOReturn n1c_sdma_submit(const N1cRef &ref, const void *inBuf, uint32_t inBytes,
                         rdna4n_sdma_submit_out *out);
IOReturn n1c_sdma_wait(const N1cRef &ref, uint64_t targetSeq, uint64_t timeoutNs,
                       uint64_t out[3]);

} // namespace amdgpu
