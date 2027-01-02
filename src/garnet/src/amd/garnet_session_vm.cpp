// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_session_vm.cpp: Session lifecycle, ranked lock ownership, dynamic VMID
// pool (VMID 8 WS + pooled VMIDs 9..15), 4-level GFX12 GemVa / PRT sparse VM,
// TLB invalidation, info/video/timestamp/reg queries, and S3/RunPM context hooks.

#include "garnet_submit_internal.hpp"
#include <libkern/OSAtomic.h>
#include "../GarnetNativeClient.hpp"
#include "../webkit_mmap_hook.hpp"
#include "amdgpu_asic.h"
#include "garnet_boot_default_pure.h"
#include "garnet_display_vm.h"
#include "garnet_s3_pm_pure.h"
#include "garnet_vcn_control_pure.h"
#include "garnet_vcn_ring.h"
#include "garnet_trace_ring.hpp"
#include "garnet_trace_ring_pure.h"
#include "mes_kern_gfx.hpp"

namespace rdna4native { namespace s1c {
PtShadowPool *gPtShadowPool { nullptr };
} } // namespace rdna4native::s1c

namespace amdgpu {

namespace {

PtShadowPool gPtShadowStorage {};

void *pt_shadow_kernel_alloc(void *, size_t bytes) {
    return IOMalloc(bytes);
}

void pt_shadow_kernel_free(void *, void *ptr, size_t bytes) {
    if (ptr) IOFree(ptr, bytes);
}

void pt_shadow_ensure_init_locked() {
    if (!n1c_pt_shadow_on()) return;
    if (!gPtShadowStorage.initialized) {
        const PtShadowAllocOps ops { &pt_shadow_kernel_alloc, &pt_shadow_kernel_free, nullptr };
        gPtShadowStorage.init(ops, kPtShadowDefaultCapBlocks);
        __atomic_store_n(&rdna4native::s1c::gPtShadowPool, &gPtShadowStorage, __ATOMIC_RELEASE);
    }
}

} // namespace

// ---- Global engine state definitions ---------------------------------------
IOLock *gSessionTableLock { nullptr };
IOLock *gVramPoolLock     { nullptr };
IOLock *gVmidLock         { nullptr };
IOLock *gRingLock         { nullptr };
IOLock *gKcqRingLock      { nullptr };
IOLock *gSdmaLock         { nullptr };
IOLock *gClearPtLock      { nullptr };
IOLock *gHangLock         { nullptr };
IOLock *gTlbLock          { nullptr };
IOLock *gWaitLock         { nullptr };
IOLock *gPmWaitLock       { nullptr };

BringupContext *gCtx            { nullptr };
Session         gSess           {};
Session        *gSlot[kMaxSessions] {};
uint32_t        gNextSessionId  { 1u };
uint32_t        gActiveSessions { 0u };
uint32_t        gWsSlot         { kMaxSessions };

VRAMAllocation  gPt[kArenaReserve]     {};
uint16_t        gPtFree[kArenaReserve] {};
uint32_t        gPtN            { 0u };
uint32_t        gPtFreeN        { 0u };
uint64_t        gGlobalPrtMaps  { 0ull };

rdna4vmid::Pool gVmidPool       {};
uint64_t        gFenceWinBaseMc { 0ull };
uint64_t        gUmqGartBaseMc  { 0ull };
uint64_t        gS3StageGartMc   { 0ull };
uint64_t        gS3DccVramGartMc { 0ull };
uint64_t        gParkRootPa     { 0ull };
VRAMAllocation  gParkRootVram   {};
uint64_t        gSqTrapPagePa   { 0ull };
VRAMAllocation  gSqTrapPageVram {};
volatile uint64_t gSqTrapAbortsTotal { 0ull };

uint64_t                     gWc                 { 0ull };
uint64_t                     gGfxEmitted         { 0ull };
uint64_t                     gGfxRetired         { 0ull };
uint64_t                     gKcqEmitted         { 0ull };
uint64_t                     gKcqRetired         { 0ull };
uint64_t                     gGfxSubmitCount     { 0ull };
uint64_t                     gKcqSubmitCount     { 0ull };
uint64_t                     gKcqWaitCount       { 0ull };
uint64_t                     gKcqTimeoutCount    { 0ull };
uint64_t                     gKcqRecoverCount    { 0ull };
uint64_t                     gKcqRecoverFailCount{ 0ull };
rdna4native::g2::OwnerLog    gOwners             {};
rdna4native::g2::OwnerLog    gKcqOwners          {};
garnet_telem::RingAcctState  gGfxAcct            {};
garnet_telem::RingAcctState  gKcqAcct            {};
SubmitStampEntry             gSubmitStamps[kSubmitStampRing] {};
uint64_t                     gGpuTotalBusyNs     { 0ull };
uint64_t                     gGpuBusyWindowStartNs { 0ull };
uint64_t                     gGpuBusyWindowNs    { 0ull };

uint64_t          gSysHeldBytes      { 0ull };
uint64_t          gSysPendingBytes   { 0ull };
uint64_t          gAppVramHeld       { 0ull };
uint64_t          gAppVisHeld        { 0ull };
uint32_t          gLiveUserBar0Mmaps { 0u };
DeferredVramFree  gDeferredFrees[kMaxDeferredFrees] {};
uint32_t          gDeferredFreeCount { 0u };

PciBar   gPciBars[kMaxPciBars] {};
uint32_t gPciBarCount   { 0u };
bool     gBar0Conflict  { false };
uint64_t gHostDramTop   { 0ull };

garnets3::SuspendBarrier gPmBarrier {};
N1cPmWakeFn              gPmWakeFn  { nullptr };
void                    *gPmWakeCtx { nullptr };
S3EvictChunk            *gS3Evict      { nullptr };
uint32_t                 gS3EvictCap   { 0u };
uint32_t                 gS3EvictCount { 0u };
uint64_t                 gS3EvictBytes { 0ull };

Hang             gHang         {};
Hang             gKcqHang      {};
uint64_t         gKcqLastWsSeq { 0ull };
G2ResetCounters  gG2Stat       {};
KcqResetCounters gKcqResetStat {};
rdna4native::g2::ResetImpact gResetImpact {};
G5CreditState    gG5State      {};
uint32_t         gWsSessId     { 0u };

volatile uint64_t gIrqEpoch          { 0ull };
uint32_t          gIrqWaitLatch      { rdna4latch::kLatchUnset };
uint32_t          gDccLatch          { rdna4latch::kLatchUnset };
uint32_t          gHugePageLatch     { rdna4latch::kLatchUnset };
uint32_t          gPtShadowLatch     { rdna4latch::kLatchUnset };
uint32_t          gAsyncComputeLatch { rdna4latch::kLatchUnset };
uint32_t          gMultiLatch        { rdna4latch::kLatchUnset };
uint32_t          gG1Latch           { rdna4latch::kLatchUnset };
uint32_t          gSqTrapLatch       { rdna4latch::kLatchUnset };

sdma_user::SdmaUserRingManager        gSdmaUserRings   {};
timeline::TimelineSyncobjManager      gTimelineMgr     {};
mes_umq::MesUmqManager                gMesUmq          {};
rdna4n_session_seqno_page            *gSeqnoPages[kMaxSessions] {};
uint32_t                              gVramPressureLevel { RDNA4N_VRAM_PRESSURE_NORMAL };
rdna4native::s1c::HdpInvTracker       gHdpInvTracker     {};

namespace {

volatile uint32_t gLocksReady { 0u };

void ensure_fence_windows_locked() {
    if (gFenceWinBaseMc != 0ull || !gCtx || !gCtx->dev) return;
    // Reserve RDNA4N_FENCE_SLOTS (16) GART pages per session slot (256 * 16 = 4096 pages = 16 MiB)
    // so every session owns a fixed, stable GART fence window across VMID rebinds.
    const uint64_t totalPages = static_cast<uint64_t>(kMaxSessions) *
                                static_cast<uint64_t>(RDNA4N_FENCE_SLOTS);
    const uint64_t bytes = totalPages * kPage;
    if (gCtx->gmc.gart_bump_offset < kPage) {
        gCtx->gmc.gart_bump_offset = kPage;
    }
    if (gCtx->gmc.gart_bump_offset + bytes > gCtx->gmc.gart_size) return;

    const uint64_t off = gCtx->gmc.gart_bump_offset;
    const uint64_t firstPte = off >> kPageShift;
    const uint64_t dummyPte = (gCtx->gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
    if (gCtx->gmc.dummy_page_bus != 0ull &&
        bar0_range_ok(*gCtx->dev, gCtx->gmc.gart_pt_vram_offset + firstPte * 8ull, totalPages * 8ull)) {
        for (uint64_t i = 0ull; i < totalPages; ++i) {
            WBAR0_64_WC(*gCtx->dev, gCtx->gmc.gart_pt_vram_offset + (firstPte + i) * 8ull, dummyPte);
        }
        storeFence();
        (void)gmc_hdp_flush(*gCtx->dev);
    }
    gFenceWinBaseMc = gCtx->gmc.gart_start + off;
    gCtx->gmc.gart_bump_offset += bytes;
}

void ensure_umq_gart_window_locked(BringupContext &ctx) {
    if (gUmqGartBaseMc != 0ull || !ctx.dev || !ctx.gmc.inited) return;
    const uint64_t totalPages = mes_umq::MesUmqManager::kTotalGartPages;
    const uint64_t bytes = mes_umq::MesUmqManager::kTotalGartBytes;
    if (ctx.gmc.gart_bump_offset < kPage) {
        ctx.gmc.gart_bump_offset = kPage;
    }
    if (bytes > ctx.gmc.gart_size || ctx.gmc.gart_bump_offset > ctx.gmc.gart_size - bytes) {
        return;
    }
    const uint64_t off = ctx.gmc.gart_bump_offset;
    const uint64_t firstPte = off >> kPageShift;
    const uint64_t dummyPte = (ctx.gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
    if (ctx.gmc.dummy_page_bus != 0ull &&
        bar0_range_ok(*ctx.dev, ctx.gmc.gart_pt_vram_offset + firstPte * 8ull, totalPages * 8ull)) {
        for (uint64_t i = 0ull; i < totalPages; ++i) {
            WBAR0_64_WC(*ctx.dev, ctx.gmc.gart_pt_vram_offset + (firstPte + i) * 8ull, dummyPte);
        }
        storeFence();
        (void)gmc_hdp_flush(*ctx.dev);
    }
    gUmqGartBaseMc = ctx.gmc.gart_start + off;
    ctx.gmc.gart_bump_offset += bytes;
}

kern_return_t umq_gart_write_page(BringupContext *bc, uint64_t gartPageMc, uint64_t physPage) {
    if (!bc || !bc->dev || !bc->gmc.inited || !bc->gmc.gfxhub.inited) return kIOReturnNotReady;
    if (gUmqGartBaseMc == 0ull || (gartPageMc & (kPage - 1ull)) != 0ull ||
        (physPage & (kPage - 1ull)) != 0ull || physPage == 0ull) {
        return kIOReturnBadArgument;
    }
    const uint64_t endMc = gUmqGartBaseMc + mes_umq::MesUmqManager::kTotalGartBytes;
    if (gartPageMc < gUmqGartBaseMc || gartPageMc >= endMc ||
        gartPageMc < bc->gmc.gart_start || gartPageMc >= bc->gmc.gart_end) {
        return kIOReturnBadArgument;
    }
    const uint64_t pteIdx = (gartPageMc - bc->gmc.gart_start) >> kPageShift;
    const uint64_t pteOff = bc->gmc.gart_pt_vram_offset + pteIdx * 8ull;
    if (!bar0_range_ok(*bc->dev, pteOff, 8ull)) return kIOReturnNoSpace;

    ScopedGfxOffGuard gfxGuard(*bc->dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    ScopedLock tlb(gTlbLock);
    const uint64_t pte = (physPage & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
    WBAR0_64_WC(*bc->dev, pteOff, pte);
    storeFence();
    (void)gmc_hdp_flush(*bc->dev);
    const kern_return_t kr = gmc_flush_gpu_tlb_awake(*bc->dev, bc->gmc, bc->gmc.gfxhub, 0u, 0u);
    if (kr != kIOReturnSuccess) {
        AMDGPU_LOG("native", "umq_gart_write_page flush_vmid0 FAILED kr=0x%x", kr);
    }
    return kr;
}

kern_return_t umq_gart_map_page_cb(void *cbCtx, uint64_t gartPageMc, uint64_t physPage) {
    return umq_gart_write_page(static_cast<BringupContext *>(cbCtx), gartPageMc, physPage);
}

void umq_gart_unmap_page_cb(void *cbCtx, uint64_t gartPageMc) {
    auto *bc = static_cast<BringupContext *>(cbCtx);
    if (!bc || !bc->dev || bc->gmc.dummy_page_bus == 0ull) return;
    (void)umq_gart_write_page(bc, gartPageMc, bc->gmc.dummy_page_bus);
}

void umq_unpin_slot_locked(Session *s, uint32_t pinIdx) {
    if (!s || pinIdx >= GARNET_UMQ_MAX_QUEUES_PER_SESSION) return;
    GarnetUmqVaPinSet &pins = s->umqPins[pinIdx];
    if (!pins.active) return;
    for (uint32_t i = 0u; i < pins.count && i < GARNET_UMQ_MAX_PINNED_BOS; ++i) {
        const uint32_t h = pins.bo_handles[i];
        if (h > 0u && h < RDNA4N_MAX_BOS && s->boUsed && s->boUsed[h] && s->bo[h].umqPinCount > 0u) {
            s->bo[h].umqPinCount--;
        }
    }
    pins = GarnetUmqVaPinSet{};
}

void ensure_park_root_locked() {
    if (gParkRootPa != 0ull || !gCtx || !gCtx->dev) return;
    VRAMAllocation a {};
    if (!gCtx->gmc.vram_alloc.alloc(kPage, kPage, &a)) return;
    const uint64_t off = a.gpu_va - gCtx->gmc.vram_start;
    if (!bar0_range_ok(*gCtx->dev, off, kPage)) {
        gCtx->gmc.vram_alloc.free(a);
        return;
    }
    bar0_memset_vram(*gCtx->dev, off, 0u, kPage);
    storeFence();
    gParkRootVram = a;
    gParkRootPa = pa_of_mc(a.gpu_va);
    mes_kern_gfx_set_park_root(gParkRootPa);
}

void sq_trap_upload_vram_page_locked() {
    if (gSqTrapPageVram.size < kPage || !gCtx || !gCtx->dev) return;
    const uint64_t off = gSqTrapPageVram.gpu_va - gCtx->gmc.vram_start;
    if (!bar0_range_ok(*gCtx->dev, off, kPage)) return;
    // Upload the 4 KiB trap handler page in 128-byte chunks to keep kernel stack usage small.
    constexpr uint32_t kChunkDw = 32u;
    uint32_t chunk[kChunkDw];
    for (uint32_t base = 0u; base < garnet_sq_trap::kSqTrapPageDwords; base += kChunkDw) {
        for (uint32_t j = 0u; j < kChunkDw; ++j) {
            const uint32_t idx = base + j;
            chunk[j] = (idx < garnet_sq_trap::kSqTrapHandlerWordCount)
                           ? garnet_sq_trap::kSqTrapHandlerWords[idx]
                           : garnet_sq_trap::kSqTrapEndpgmWord;
        }
        bar0_memcpy_to_vram(*gCtx->dev, off + static_cast<uint64_t>(base) * 4ull,
                            chunk, sizeof(chunk));
    }
    storeFence();
    (void)gmc_hdp_flush(*gCtx->dev);
}

// Allocates the single shared 4 KiB RO+X GFX12 SQ trap handler VRAM page
// (caller holds gVramPoolLock; never nests gVmidLock).
void ensure_sq_trap_page_locked() {
    if (gSqTrapPagePa != 0ull || !n1c_sq_trap_on() || !gCtx || !gCtx->dev) return;
    VRAMAllocation a {};
    if (!gCtx->gmc.vram_alloc.alloc(kPage, kPage, &a)) return;
    const uint64_t off = a.gpu_va - gCtx->gmc.vram_start;
    if (!bar0_range_ok(*gCtx->dev, off, kPage)) {
        gCtx->gmc.vram_alloc.free(a);
        return;
    }
    gSqTrapPageVram = a;
    gSqTrapPagePa   = pa_of_mc(a.gpu_va);
    sq_trap_upload_vram_page_locked();
}

static_assert(rdna4vmid::kSdmaDomains == GARNET_SDMA_MAX_SLOTS &&
              rdna4vmid::kDomainSdma0 + rdna4vmid::kSdmaDomains == rdna4vmid::kMaxDomains,
              "one VMID fence domain per SDMA user slot, last in the list");

bool gfx_vmid_reached_cb(void *, uint32_t domain, uint64_t seq) {
    if (domain == rdna4vmid::kDomainGfx) {
        return gfx_seq_read() >= seq;
    }
    if (domain == rdna4vmid::kDomainCompute) {
        return kcq_seq_read() >= seq;
    }
    if (domain >= rdna4vmid::kDomainSdma0) {
        return gSdmaUserRings.isSeqRetired(seq);
    }
    return true;
}

bool session_alloc_tables(Session *s) {
    if (!s) return false;
    s->boUsed      = static_cast<uint8_t *>(IOMalloc(RDNA4N_MAX_BOS * sizeof(uint8_t)));
    s->bo          = static_cast<Bo *>(IOMalloc(RDNA4N_MAX_BOS * sizeof(Bo)));
    s->boFreeStack = static_cast<uint16_t *>(IOMalloc(RDNA4N_MAX_BOS * sizeof(uint16_t)));
    s->maps        = static_cast<VaEnt *>(IOMalloc(kMaxMaps * sizeof(VaEnt)));
    s->vaOrder     = static_cast<uint16_t *>(IOMalloc(kMaxMaps * sizeof(uint16_t)));
    if (!s->boUsed || !s->bo || !s->boFreeStack || !s->maps || !s->vaOrder) {
        if (s->boUsed)      { IOFree(s->boUsed, RDNA4N_MAX_BOS * sizeof(uint8_t)); s->boUsed = nullptr; }
        if (s->bo)          { IOFree(s->bo, RDNA4N_MAX_BOS * sizeof(Bo)); s->bo = nullptr; }
        if (s->boFreeStack) { IOFree(s->boFreeStack, RDNA4N_MAX_BOS * sizeof(uint16_t)); s->boFreeStack = nullptr; }
        if (s->maps)        { IOFree(s->maps, kMaxMaps * sizeof(VaEnt)); s->maps = nullptr; }
        if (s->vaOrder)     { IOFree(s->vaOrder, kMaxMaps * sizeof(uint16_t)); s->vaOrder = nullptr; }
        return false;
    }
    bzero(s->boUsed, RDNA4N_MAX_BOS * sizeof(uint8_t));
    bzero(s->bo, RDNA4N_MAX_BOS * sizeof(Bo));
    bzero(s->maps, kMaxMaps * sizeof(VaEnt));
    bzero(s->vaOrder, kMaxMaps * sizeof(uint16_t));
    // Populate O(1) free-handle stack so handle 1 pops first.
    s->boFreeTop = 0u;
    for (uint32_t h = RDNA4N_MAX_BOS - 1u; h >= 1u; --h) {
        s->boFreeStack[s->boFreeTop++] = static_cast<uint16_t>(h);
    }
    s->boCount = 0u;
    s->vaCount = 0u;
    s->vaFreeHint = 0u;
    s->vaHighWater = 0u;
    session_invalidate_exec_hints(s);
    return true;
}

void session_free_tables(Session *s) {
    if (!s) return;
    if (s->boUsed)      { IOFree(s->boUsed, RDNA4N_MAX_BOS * sizeof(uint8_t)); s->boUsed = nullptr; }
    if (s->bo)          { IOFree(s->bo, RDNA4N_MAX_BOS * sizeof(Bo)); s->bo = nullptr; }
    if (s->boFreeStack) { IOFree(s->boFreeStack, RDNA4N_MAX_BOS * sizeof(uint16_t)); s->boFreeStack = nullptr; }
    if (s->maps)        { IOFree(s->maps, kMaxMaps * sizeof(VaEnt)); s->maps = nullptr; }
    if (s->vaOrder)        { IOFree(s->vaOrder, kMaxMaps * sizeof(uint16_t)); s->vaOrder = nullptr; }
    vram_low_va_destroy(s->lowVa);
    if (s->videoIbScratch) { IOFree(s->videoIbScratch, static_cast<size_t>(kVideoArenaPages) * kPage); s->videoIbScratch = nullptr; }
    garnet_vcn_ib_ring_reset(&s->videoIbRing);
    for (uint32_t sl = 0u; sl < kVideoIbSlots; ++sl) {
        for (uint32_t i = 0u; i < kVideoIbPages; ++i) s->videoIbPa[sl][i] = 0ull;
        s->videoProbPa[sl] = 0ull;
    }
    s->videoIbPrevUsedWords = 0u;
    s->videoIbPrevTailWord = 0u;
    s->videoProbDirty = false;
    s->boFreeTop = 0u;
    s->boCount = 0u;
    s->vaCount = 0u;
    s->vaFreeHint = 0u;
    s->vaHighWater = 0u;
}

} // namespace

static bool ensure_n1c_lock_once(IOLock **slot) {
    if (__atomic_load_n(slot, __ATOMIC_ACQUIRE) != nullptr) return true;
    IOLock *l = IOLockAlloc();
    if (!l) return false;
    if (!OSCompareAndSwapPtr(nullptr, l, slot)) {
        IOLockFree(l);
    }
    return __atomic_load_n(slot, __ATOMIC_ACQUIRE) != nullptr;
}

// ---- Lock bootstrap --------------------------------------------------------
bool n1c_ensure_locks() {
    if (__atomic_load_n(&gLocksReady, __ATOMIC_ACQUIRE) != 0u) return true;
    const bool ok =
        ensure_n1c_lock_once(&gSessionTableLock) &&
        ensure_n1c_lock_once(&gVramPoolLock) &&
        ensure_n1c_lock_once(&gVmidLock) &&
        ensure_n1c_lock_once(&gRingLock) &&
        ensure_n1c_lock_once(&gKcqRingLock) &&
        ensure_n1c_lock_once(&gSdmaLock) &&
        ensure_n1c_lock_once(&gClearPtLock) &&
        ensure_n1c_lock_once(&gHangLock) &&
        ensure_n1c_lock_once(&gTlbLock) &&
        ensure_n1c_lock_once(&gWaitLock) &&
        ensure_n1c_lock_once(&gPmWaitLock) &&
        ensure_n1c_lock_once(&gSess.lock);
    if (!ok) return false;
    __atomic_store_n(&gSlot[0], &gSess, __ATOMIC_RELEASE);
    n1c_utcl2_init();
    {
        ScopedLock vp(gVramPoolLock);
        pt_shadow_ensure_init_locked();
    }
    __atomic_store_n(&gLocksReady, 1u, __ATOMIC_RELEASE);
    return true;
}

// ---- Latches & host memory sizing ------------------------------------------
void n1c_latch_pci_bars(const uint64_t *bases, const uint64_t *sizes, uint32_t count) {
    if (!n1c_ensure_locks()) return;
    ScopedLock lk(gSessionTableLock);
    gPciBarCount = 0u;
    if (!bases || !sizes) return;
    const uint32_t n = count < kMaxPciBars ? count : kMaxPciBars;
    for (uint32_t i = 0u; i < n; ++i) {
        if (sizes[i] == 0ull) continue;
        gPciBars[gPciBarCount++] = PciBar{ bases[i], sizes[i] };
    }
}

void n1c_latch_bar0_conflict(bool conflict) {
    __atomic_store_n(&gBar0Conflict, conflict, __ATOMIC_RELEASE);
}

void n1c_set_host_dram_top(uint64_t dramTop) {
    __atomic_store_n(&gHostDramTop, dramTop, __ATOMIC_RELEASE);
}

bool n1c_refuse_legacy(uint32_t site) {
    return native_s1b_refuse(site);
}

static volatile uint32_t gKillSwitch { 0u };

bool n1c_kill_switch() {
    return __atomic_load_n(&gKillSwitch, __ATOMIC_ACQUIRE) != 0u;
}

void n1c_set_kill_switch(bool on) {
    __atomic_store_n(&gKillSwitch, on ? 1u : 0u, __ATOMIC_RELEASE);
}

bool n1c_multi_latched_on() {
    uint32_t v = __atomic_load_n(&gMultiLatch, __ATOMIC_ACQUIRE);
    if (v == rdna4latch::kLatchUnset) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-multisession", &arg, sizeof(arg)) ||
                             PE_parse_boot_argn("garnet-multi", &arg, sizeof(arg));
        v = rdna4native::g2::latch_value(present, arg);
        __atomic_store_n(&gMultiLatch, v, __ATOMIC_RELEASE);
    }
    return rdna4native::g2::latch_is_on(v);
}

bool multi_on() { return n1c_multi_latched_on(); }

bool n1c_is_open() {
    return __atomic_load_n(&gActiveSessions, __ATOMIC_ACQUIRE) != 0u;
}

bool n1c_ws_is_open() {
    return __atomic_load_n(&gWsSlot, __ATOMIC_ACQUIRE) < kMaxSessions;
}

uint64_t host_physmem_bytes() {
    return ::max_mem;
}

uint64_t host_cap_now() {
    return sys_wired_cap(host_physmem_bytes());
}

// ---- Session lookup & O(1) BO / MRU IB helpers -----------------------------
Session *session_acquire(const N1cRef &ref) {
    if (ref.slot >= kMaxSessions || ref.id == 0u) return nullptr;
    Session *s = nullptr;
    {
        ScopedLock tbl(gSessionTableLock);
        s = gSlot[ref.slot];
    }
    if (!s || !s->lock) return nullptr;
    IOLockLock(s->lock);
    if (!s->open || s->id != ref.id) {
        IOLockUnlock(s->lock);
        return nullptr;
    }
    return s;
}

void session_invalidate_exec_hints(Session *s) {
    if (!s) return;
    for (uint32_t i = 0u; i < kExecHintEntries; ++i) s->execHint[i] = kMaxMaps;
    s->execHintPos = 0u;
}

void session_sync_prt(Session *s) {
    if (!s || !s->maps || !s->vaOrder) return;
    const PrtStats st = va_idx_prt_stats(s->maps, s->vaOrder, s->vaCount);
    const int64_t delta = static_cast<int64_t>(st.maps) - static_cast<int64_t>(s->prtMaps);
    s->prtMaps = st.maps;
    s->prtPages = st.pages;
    if (delta > 0) {
        __atomic_fetch_add(&gGlobalPrtMaps, static_cast<uint64_t>(delta), __ATOMIC_RELAXED);
    } else if (delta < 0) {
        const uint64_t sub = static_cast<uint64_t>(-delta);
        uint64_t cur = __atomic_load_n(&gGlobalPrtMaps, __ATOMIC_RELAXED);
        while (!__atomic_compare_exchange_n(&gGlobalPrtMaps, &cur, cur >= sub ? (cur - sub) : 0ull,
                                            true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    }
}

uint32_t session_alloc_bo_handle(Session *s) {
    if (!s || !s->boFreeStack || s->boFreeTop == 0u) return 0u;
    const uint32_t h = s->boFreeStack[--s->boFreeTop];
    s->boUsed[h] = 1u;
    ++s->boCount;
    return h;
}

void session_free_bo_handle(Session *s, uint32_t handle) {
    if (!s || handle == 0u || handle >= RDNA4N_MAX_BOS || !s->boUsed || !s->boUsed[handle]) return;
    s->boUsed[handle] = 0u;
    s->bo[handle] = Bo{};
    if (s->boFreeStack && s->boFreeTop < RDNA4N_MAX_BOS) {
        s->boFreeStack[s->boFreeTop++] = static_cast<uint16_t>(handle);
    }
    if (s->boCount > 0u) --s->boCount;
}

bool session_exec_covered_mru(Session *s, uint64_t start, uint32_t bytes) {
    if (!s || !s->maps || !s->vaOrder || bytes == 0u || start > ~0ull - static_cast<uint64_t>(bytes)) {
        return false;
    }
    const uint64_t end = start + static_cast<uint64_t>(bytes);
    // O(1) fast path: check 4-entry MRU IB-VA cache before O(log N) binary search.
    for (uint32_t i = 0u; i < kExecHintEntries; ++i) {
        const uint32_t slot = s->execHint[i];
        if (slot < kMaxMaps) {
            const VaEnt &e = s->maps[slot];
            if (va_exec_entry_ok(e) && start >= e.start && (end - e.start) <= e.size) {
                return true;
            }
        }
    }
    uint32_t hit = kMaxMaps;
    if (!va_idx_exec_covered_hint(s->maps, kMaxMaps, s->vaOrder, s->vaCount, start, bytes, &hit)) {
        return false;
    }
    if (hit < kMaxMaps) {
        s->execHint[s->execHintPos] = hit;
        s->execHintPos = (s->execHintPos + 1u) % kExecHintEntries;
    }
    return true;
}

// ---- Hardware VMID & TLB management ----------------------------------------
void fault_snap_awake(uint32_t *statusLo, uint32_t *statusHi, uint64_t *addr) {
    if (statusLo) *statusLo = 0u;
    if (statusHi) *statusHi = 0u;
    if (addr) *addr = 0ull;
    if (!gCtx || !gCtx->dev || !gCtx->gmc.gfxhub.inited) return;
    const auto &dev = *gCtx->dev;
    if (!dev.gfxoffAwakeForMmio()) return;
    const auto &hub = gCtx->gmc.gfxhub;
    if (statusLo) {
        *statusLo = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_l2_protection_fault_status));
    }
    if (statusHi && dev.ip.isResolved(IPBlock::GC, 0)) {
        const uint32_t hiReg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC,
            CPRegs::GCVM_L2_PROTECTION_FAULT_STATUS_HI32.baseIndex,
            CPRegs::GCVM_L2_PROTECTION_FAULT_STATUS_HI32.offset);
        *statusHi = RREG32(dev, hiReg);
    }
    if (addr) {
        const uint64_t lo = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_l2_protection_fault_addr_lo));
        const uint64_t hi = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_l2_protection_fault_addr_hi));
        *addr = ((hi << 32) | lo) << kPageShift;
    }
}

void fault_snap(uint32_t *statusLo, uint32_t *statusHi, uint64_t *addr) {
    if (statusLo) *statusLo = 0u;
    if (statusHi) *statusHi = 0u;
    if (addr) *addr = 0ull;
    if (!gCtx || !gCtx->dev || !gCtx->gmc.gfxhub.inited) return;
    ScopedGfxOffGuard gfxGuard(*gCtx->dev);
    if (!gfxGuard.ok()) return;
    fault_snap_awake(statusLo, statusHi, addr);
}

IOReturn ctx_prepare_vmid_locked(uint32_t vmid, uint64_t rootPa) {
    if (!gCtx || !gCtx->dev || !gCtx->gmc.gfxhub.inited || !vmid_ok(vmid) || !pa_encodable(rootPa)) {
        return kIOReturnBadArgument;
    }
    const auto &dev = *gCtx->dev;
    const auto &hub = gCtx->gmc.gfxhub;
    // Caller holds outer ScopedGfxOffGuard before gVmidLock.
    if (!dev.gfxoffAwakeForMmio()) return kIOReturnNotReady;
    const uint32_t idx = vmid - 1u;

    const uint32_t baseLoReg  = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx0_pt_base_lo)  + vmid * hub.ctx_addr_distance;
    const uint32_t baseHiReg  = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx0_pt_base_hi)  + vmid * hub.ctx_addr_distance;
    const uint32_t startLoReg = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_start_lo) + idx  * hub.ctx_addr_distance;
    const uint32_t startHiReg = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_start_hi) + idx  * hub.ctx_addr_distance;
    const uint32_t endLoReg   = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_end_lo)   + idx  * hub.ctx_addr_distance;
    const uint32_t endHiReg   = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_end_hi)   + idx  * hub.ctx_addr_distance;
    const uint32_t cntlReg    = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_cntl)        + idx  * hub.ctx_distance;

    const uint64_t lastPfn = kMaxPfn - 1ull;
    const uint64_t root = rootPa | kPteValid;
    WREG32(dev, startLoReg, 0u);
    WREG32(dev, startHiReg, 0u);
    WREG32(dev, endLoReg, static_cast<uint32_t>(lastPfn & 0xFFFFFFFFull));
    WREG32(dev, endHiReg, static_cast<uint32_t>(lastPfn >> 32));
    WREG32(dev, baseLoReg, static_cast<uint32_t>(root & 0xFFFFFFFFull));
    WREG32(dev, baseHiReg, static_cast<uint32_t>(root >> 32));

    const uint32_t curCntl = RREG32(dev, cntlReg);
    if (curCntl == 0xFFFFFFFFu) return kIOReturnIOError;
    const uint32_t nextCntl = cntl_native(curCntl);
    WREG32(dev, cntlReg, nextCntl);
    const uint32_t rb = RREG32(dev, cntlReg);
    if (!ctx_geometry_ok(rb)) {
        return kIOReturnIOError;
    }
    return kIOReturnSuccess;
}

IOReturn program_root_locked(uint32_t vmid, uint64_t rootPa) {
    if (!gCtx || !gCtx->dev || !gCtx->gmc.gfxhub.inited || !vmid_ok(vmid) || !pa_encodable(rootPa)) {
        return kIOReturnBadArgument;
    }
    const auto &dev = *gCtx->dev;
    // Caller holds outer ScopedGfxOffGuard before gVmidLock.
    if (!dev.gfxoffAwakeForMmio()) return kIOReturnNotReady;
    const auto &hub = gCtx->gmc.gfxhub;
    const uint32_t idx = vmid - 1u;
    const uint32_t baseLoReg  = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx0_pt_base_lo)  + vmid * hub.ctx_addr_distance;
    const uint32_t baseHiReg  = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx0_pt_base_hi)  + vmid * hub.ctx_addr_distance;
    const uint32_t startLoReg = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_start_lo) + idx  * hub.ctx_addr_distance;
    const uint32_t startHiReg = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_start_hi) + idx  * hub.ctx_addr_distance;
    const uint32_t endLoReg   = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_end_lo)   + idx  * hub.ctx_addr_distance;
    const uint32_t endHiReg   = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_end_hi)   + idx  * hub.ctx_addr_distance;
    const uint64_t root = rootPa | kPteValid;
    const uint64_t lastPfn = kMaxPfn - 1ull;
    WREG32(dev, baseLoReg, static_cast<uint32_t>(root & 0xFFFFFFFFull));
    WREG32(dev, baseHiReg, static_cast<uint32_t>(root >> 32));
    WREG32(dev, startLoReg, 0u);
    WREG32(dev, startHiReg, 0u);
    WREG32(dev, endLoReg, static_cast<uint32_t>(lastPfn & 0xFFFFFFFFull));
    WREG32(dev, endHiReg, static_cast<uint32_t>(lastPfn >> 32));
    (void)RREG32(dev, endHiReg);
    return flush_vmid_locked(vmid);
}

namespace vcn5 {

kern_return_t mmhub_vmid_regs(const BringupContext &ctx, uint32_t vmid, VcnVmRegs &regs, uint32_t engine) {
    if (!ctx.dev || !ctx.gmc.mmhub.inited || !vmid_ok(vmid) || engine > 17u) {
        return kIOReturnBadArgument;
    }
    const auto &dev = *ctx.dev;
    const auto &hub = ctx.gmc.mmhub;
    const uint32_t idx = vmid - 1u;
    regs.contextControl      = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_cntl)              + idx    * hub.ctx_distance;
    regs.baseLo              = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx0_pt_base_lo)        + vmid   * hub.ctx_addr_distance;
    regs.baseHi              = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx0_pt_base_hi)        + vmid   * hub.ctx_addr_distance;
    regs.startLo             = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_start_lo)       + idx    * hub.ctx_addr_distance;
    regs.startHi             = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_start_hi)       + idx    * hub.ctx_addr_distance;
    regs.endLo               = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_end_lo)         + idx    * hub.ctx_addr_distance;
    regs.endHi               = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.ctx1_pt_end_hi)         + idx    * hub.ctx_addr_distance;
    regs.invalidateSemaphore = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_invalidate_eng0_sem) + engine * hub.eng_distance;
    regs.invalidateRequest   = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_invalidate_eng0_req) + engine * hub.eng_distance;
    regs.invalidateAck       = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_invalidate_eng0_ack) + engine * hub.eng_distance;
    return kIOReturnSuccess;
}

} // namespace vcn5

IOReturn flush_vmid_locked(uint32_t vmid) {
    if (!gCtx || !gCtx->dev || !gCtx->gmc.gfxhub.inited || !vmid_ok(vmid)) {
        return kIOReturnNotReady;
    }
    if (!gCtx->dev->gfxoffAwakeForMmio()) return kIOReturnNotReady;
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*gCtx->dev);
    const kern_return_t kr = gmc_flush_gpu_tlb_awake(*gCtx->dev, gCtx->gmc, gCtx->gmc.gfxhub, vmid, 0u);
    if (kr != kIOReturnSuccess) {
        AMDGPU_LOG("native", "flush_vmid(%u) FAILED kr=0x%x", vmid, kr);
        return kr;
    }
    return kIOReturnSuccess;
}

IOReturn flush_vmid(uint32_t vmid) {
    if (!gCtx || !gCtx->dev || !gCtx->gmc.gfxhub.inited || !vmid_ok(vmid)) {
        return kIOReturnNotReady;
    }
    ScopedGfxOffGuard gfxGuard(*gCtx->dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    return flush_vmid_locked(vmid);
}

IOReturn flush_vmid0_locked() {
    if (!gCtx || !gCtx->dev || !gCtx->gmc.gfxhub.inited) {
        return kIOReturnNotReady;
    }
    if (!gCtx->dev->gfxoffAwakeForMmio()) return kIOReturnNotReady;
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*gCtx->dev);
    const kern_return_t kr = gmc_flush_gpu_tlb_awake(*gCtx->dev, gCtx->gmc, gCtx->gmc.gfxhub, 0u, 0u);
    if (kr != kIOReturnSuccess) {
        AMDGPU_LOG("native", "flush_vmid0 FAILED kr=0x%x", kr);
        return kr;
    }
    return kIOReturnSuccess;
}

IOReturn flush_vmid0() {
    if (!gCtx || !gCtx->dev || !gCtx->gmc.gfxhub.inited) {
        return kIOReturnNotReady;
    }
    ScopedGfxOffGuard gfxGuard(*gCtx->dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    return flush_vmid0_locked();
}

IOReturn flush_mes_vmids() {
    if (!gCtx || !gCtx->dev || !gCtx->gmc.gfxhub.inited) {
        return kIOReturnNotReady;
    }
    ScopedGfxOffGuard gfxGuard(*gCtx->dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*gCtx->dev);
    static_assert(rdna4vmid::kMesGfxhubVmidMask != 0u &&
                  (rdna4vmid::kMesGfxhubVmidMask & ~0xFFFFu) == 0u,
                  "kMesGfxhubVmidMask must fit in uint16_t VMID bitmask");
    const kern_return_t kr = gmc_flush_gpu_tlb_mask_awake(
        *gCtx->dev, gCtx->gmc, gCtx->gmc.gfxhub,
        static_cast<uint16_t>(rdna4vmid::kMesGfxhubVmidMask), 0u);
    if (kr != kIOReturnSuccess) {
        AMDGPU_LOG("native", "flush_mes_vmids(mask=0x%x) FAILED kr=0x%x",
                   (unsigned)rdna4vmid::kMesGfxhubVmidMask, kr);
        return kr;
    }
    return kIOReturnSuccess;
}

IOReturn gart_write_ptes(uint64_t gartMc, const uint64_t *physPages, uint32_t pageCount) {
    if (!gCtx || !gCtx->dev || !gCtx->gmc.inited || !physPages || pageCount == 0u) {
        return kIOReturnBadArgument;
    }
    const uint64_t bytes = static_cast<uint64_t>(pageCount) * kPage;
    if ((gartMc & (kPage - 1ull)) != 0ull || gartMc < gCtx->gmc.gart_start ||
        gartMc >= gCtx->gmc.gart_end || bytes > (gCtx->gmc.gart_end - gartMc)) {
        return kIOReturnBadArgument;
    }
    const uint64_t firstPte = (gartMc - gCtx->gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = gCtx->gmc.gart_pt_vram_offset + firstPte * 8ull;
    const uint64_t pteBytes = static_cast<uint64_t>(pageCount) * 8ull;
    if (!bar0_range_ok(*gCtx->dev, pteByteOff, pteBytes)) {
        return kIOReturnNoSpace;
    }
    for (uint32_t i = 0u; i < pageCount; ++i) {
        const uint64_t pa = physPages[i];
        if ((pa & (kPage - 1ull)) != 0ull) return kIOReturnBadArgument;
        const uint64_t pte = (pa & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
        WBAR0_64_WC(*gCtx->dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, pte);
    }
    return flush_vmid0();
}

IOReturn gart_write_pte(uint64_t gartMc, uint64_t physPage) {
    return gart_write_ptes(gartMc, &physPage, 1u);
}

void gart_clear_fence_slots_for_bo(Session *s, uint32_t handle) {
    if (!s || handle == 0u || s->fWindowMc == 0ull || !gCtx || !gCtx->dev) return;
    bool cleared = false;
    const uint64_t dummyPa = gCtx->gmc.dummy_page_bus;
    for (uint32_t i = 0u; i < RDNA4N_FENCE_SLOTS; ++i) {
        if (s->fSlots[i].used && s->fSlots[i].handle == handle) {
            s->fSlots[i] = FenceSlot{};
            if (dummyPa != 0ull) {
                const uint64_t slotMc = s->fWindowMc + static_cast<uint64_t>(i) * kPage;
                const uint64_t pteIdx = (slotMc - gCtx->gmc.gart_start) >> kPageShift;
                const uint64_t pteOff = gCtx->gmc.gart_pt_vram_offset + pteIdx * 8ull;
                if (bar0_range_ok(*gCtx->dev, pteOff, 8ull)) {
                    WBAR0_64_WC(*gCtx->dev, pteOff, (dummyPa & ~0xFFFULL) | PTEFlags::SYSMEM_RW);
                    cleared = true;
                }
            }
        }
    }
    if (cleared) (void)flush_vmid0();
}

void gart_reset_all_fence_slots(Session *s) {
    if (!s || s->fWindowMc == 0ull || !gCtx || !gCtx->dev) return;
    bool cleared = false;
    const uint64_t dummyPa = gCtx->gmc.dummy_page_bus;
    for (uint32_t i = 0u; i < RDNA4N_FENCE_SLOTS; ++i) {
        if (s->fSlots[i].used) {
            s->fSlots[i] = FenceSlot{};
            if (dummyPa != 0ull) {
                const uint64_t slotMc = s->fWindowMc + static_cast<uint64_t>(i) * kPage;
                const uint64_t pteIdx = (slotMc - gCtx->gmc.gart_start) >> kPageShift;
                const uint64_t pteOff = gCtx->gmc.gart_pt_vram_offset + pteIdx * 8ull;
                if (bar0_range_ok(*gCtx->dev, pteOff, 8ull)) {
                    WBAR0_64_WC(*gCtx->dev, pteOff, (dummyPa & ~0xFFFULL) | PTEFlags::SYSMEM_RW);
                    cleared = true;
                }
            }
        }
    }
    if (cleared) (void)flush_vmid0();
}

IOReturn session_flush_if_bound(Session *s) {
    if (!s) return kIOReturnBadArgument;
    ++s->tlbSeq;
    uint32_t vmid = 0u;
    {
        ScopedLock vl(gVmidLock);
        const uint32_t bv = s->boundVmid;
        if (bv != 0u &&
            (s->ws ? (bv == kNativeVmid)
                   : (gVmidPool.ownerOf(bv) == reinterpret_cast<uintptr_t>(s)))) {
            vmid = bv;
        }
    }
    IOReturn rc = kIOReturnSuccess;
    if (vmid != 0u) {
        rc = flush_vmid(vmid);
        if (rc == kIOReturnSuccess) {
            ScopedLock vl(gVmidLock);
            gVmidPool.noteFlushed(reinterpret_cast<uintptr_t>(s), vmid, s->tlbSeq);
        }
    }
    // Sessions with active MES 12.1 UMQ(s) execute on MES-assigned GFXHUB VMIDs (1..7)
    // outside the legacy VMID pool (8..15); invalidate UTCL2 on MES VMIDs on VM changes.
    bool flushed = (vmid != 0u);
    if (garnet_umq_pin_array_any_active(s->umqPins, GARNET_UMQ_MAX_QUEUES_PER_SESSION)) {
        const IOReturn mrc = flush_mes_vmids();
        if (rc == kIOReturnSuccess) rc = mrc;
        flushed = true;
    }
    if (!flushed && gCtx && gCtx->dev) {
        // Ensure newly written VRAM page tables are flushed out of NBIF HDP even before first bind.
        storeFence();
        (void)gmc_hdp_flush(*gCtx->dev);
    }
    return rc;
}

// True if no VMID can still walk tables that this session took out of use before the flush.
static bool session_tables_unreachable(Session *s, IOReturn flushRc) {
    if (flushRc != kIOReturnSuccess) return false;
    if (s->ws) return true;
    // A VMID quarantined under this session is skipped by the flush but may still walk its tables.
    ScopedLock vl(gVmidLock);
    const uint32_t bv = s->boundVmid;
    return bv == 0u || gVmidPool.ownerOf(bv) == reinterpret_cast<uintptr_t>(s);
}

void session_settle_rollback(Session *s, PtMem &mem) {
    const bool flushed = session_tables_unreachable(s, session_flush_if_bound(s));
    const uint32_t held = mem.lastRollbackReturned;
    {
        ScopedLock vp(gVramPoolLock);
        mem.finish_rollback(flushed);
    }
    if (!flushed) {
        AMDGPU_LOG("native", "slot %u: TLB flush after a failed mapping did not complete, %u page-table block(s) quarantined",
                   s->slot, held);
    }
}

IOReturn vmid_bind_for_submit(Session *s, uint32_t *outVmid) {
    if (!s || !outVmid || !gCtx || !gCtx->dev) return kIOReturnBadArgument;
    *outVmid = 0u;

    if (s->ws) {
        ScopedGfxOffGuard gfxGuard(*gCtx->dev);
        if (!gfxGuard.ok()) return gfxGuard.status();
        ScopedLock vl(gVmidLock);
        if (s->boundVmid != kNativeVmid) {
            const IOReturn rc = ctx_prepare_vmid_locked(kNativeVmid, s->rootPa);
            if (rc != kIOReturnSuccess) return rc;
            const IOReturn fl = flush_vmid_locked(kNativeVmid);
            if (fl != kIOReturnSuccess) return fl;
            __atomic_store_n(&s->boundVmid, kNativeVmid, __ATOMIC_RELEASE);
        }
        *outVmid = kNativeVmid;
        return kIOReturnSuccess;
    }

    const uint64_t waitStartNs = n1c_now_ns();
    const bool irqOn = n1c_irq_wait_enabled(gCtx);
    bool stallChecked = false;
    for (;;) {
        if (n1c_hung() || __atomic_load_n(&s->poisoned, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&s->faulted, __ATOMIC_ACQUIRE)) {
            return kIOReturnAborted;
        }
        const uint64_t epoch = n1c_irq_epoch();
        rdna4vmid::Grant grant {};
        rdna4vmid::Result gr = rdna4vmid::Result::Busy;
        {
            ScopedGfxOffGuard gfxGuard(*gCtx->dev);
            if (!gfxGuard.ok()) return gfxGuard.status();
            ScopedLock vl(gVmidLock);
            gr = gVmidPool.grab(reinterpret_cast<uintptr_t>(s), s->rootPa, s->tlbSeq, grant);
            if (gr != rdna4vmid::Result::Ok) {
                // Reclaim any drained quarantined VMIDs under gVmidLock and retry once.
                const uint64_t gfxR = gfx_seq_read();
                const uint64_t kcqR = kcq_seq_read();
                bool reclaimedAny = false;
                for (uint32_t vmid = kNativeVmid + 1u; vmid <= rdna4utcl2::kLastUserVmid; ++vmid) {
                    if (!gUtcl2Quarantine.is_quarantined(vmid)) continue;
                    const auto &ent = gUtcl2Quarantine.entries[vmid];
                    bool unbound = true;
                    if (ent.ownerSlot < kMaxSessions && ent.ownerSessionId != 0u) {
                        Session *os = __atomic_load_n(&gSlot[ent.ownerSlot], __ATOMIC_ACQUIRE);
                        if (os && __atomic_load_n(&os->id, __ATOMIC_ACQUIRE) == ent.ownerSessionId &&
                            __atomic_load_n(&os->boundVmid, __ATOMIC_ACQUIRE) == vmid) {
                            unbound = false;
                        }
                    }
                    if (!gVmidPool.quarantineDrained(vmid) ||
                        !gUtcl2Quarantine.can_reclaim(vmid, gfxR, kcqR, unbound)) continue;
                    if (gParkRootPa != 0ull && program_root_locked(vmid, gParkRootPa) != kIOReturnSuccess) {
                        continue;
                    }
                    if (gUtcl2Quarantine.reclaim(vmid, gfxR, kcqR, unbound)) {
                        (void)gVmidPool.reclaimQuarantined(vmid);
                        reclaimedAny = true;
                    }
                }
                if (reclaimedAny) {
                    gr = gVmidPool.grab(reinterpret_cast<uintptr_t>(s), s->rootPa, s->tlbSeq, grant);
                }
            }

            if (gr == rdna4vmid::Result::Ok) {
                if (grant.stolen && grant.prevOwner != 0u &&
                    grant.prevOwner != reinterpret_cast<uintptr_t>(s)) {
                    Session *prev = reinterpret_cast<Session *>(grant.prevOwner);
                    if (__atomic_load_n(&prev->boundVmid, __ATOMIC_ACQUIRE) == grant.vmid) {
                        __atomic_store_n(&prev->boundVmid, 0u, __ATOMIC_RELEASE);
                    }
                }
                if (grant.rebind || s->boundVmid != grant.vmid) {
                    const IOReturn rc = ctx_prepare_vmid_locked(grant.vmid, s->rootPa);
                    if (rc != kIOReturnSuccess) {
                        (void)gVmidPool.quarantine(reinterpret_cast<uintptr_t>(s), grant.vmid);
                        return rc;
                    }
                    __atomic_store_n(&s->boundVmid, grant.vmid, __ATOMIC_RELEASE);
                }
                if (grant.rebind || grant.flush) {
                    const IOReturn fl = flush_vmid_locked(grant.vmid);
                    if (fl != kIOReturnSuccess) {
                        (void)gVmidPool.quarantine(reinterpret_cast<uintptr_t>(s), grant.vmid);
                        return fl;
                    }
                    (void)gVmidPool.flushComplete(reinterpret_cast<uintptr_t>(s), grant.vmid, grant.flushSeq);
                }
                // Pin VMID under gVmidLock against cross-session steal until caller completes
                // ring/SDMA submit (noteSubmit) or aborts and calls vmid_end_submit().
                gVmidPool.beginSubmit(grant.vmid);
                *outVmid = grant.vmid;
                return kIOReturnSuccess;
            }
        }
        if (gr == rdna4vmid::Result::Exhausted) return kIOReturnNoResources;

        // All 7 app VMIDs (9..15) have in-flight work: wait for retirement instead of failing busy immediately.
        const uint64_t nowNs = n1c_now_ns();
        const uint64_t elapsed = (nowNs >= waitStartNs) ? (nowNs - waitStartNs) : 0ull;
        if (elapsed >= kWaitCapNs) {
            if (!stallChecked) {
                stallChecked = true;
                const IOReturn hrc = hang_poll();
                if (hrc != kIOReturnSuccess) return hrc;
                continue;
            }
            return kIOReturnBusy;
        }
        n1c_irq_relax(irqOn, elapsed, kWaitCapNs - elapsed, epoch);
    }
}

void vmid_end_submit(Session *s, uint32_t vmid) {
    if (!s || s->ws || vmid == 0u) return;
    ScopedLock vl(gVmidLock);
    gVmidPool.endSubmit(vmid);
}

void pt_release_session_blocks(Session *s, bool leak) {
    if (!s) return;
    if (!leak) {
        ScopedLock vp(gVramPoolLock);
        while (s->nblk > 0u) {
            const uint16_t bIdx = s->blk[--s->nblk];
            if (gPtFreeN < kArenaReserve) {
                gPtFree[gPtFreeN++] = bIdx;
            }
        }
    } else {
        ScopedLock vp(gVramPoolLock);
        PtShadowPool *const sh = pt_shadow_active();
        while (s->nblk > 0u) {
            const uint16_t bIdx = s->blk[--s->nblk];
            if (sh) sh->release_slot(bIdx);
        }
    }
    s->pagesInBlk = 4u;
    s->ptPages = 0u;
    s->nPtSpare = 0u;
    s->nPtRetired = 0u;
    s->rootPa = 0ull;
}

// ---- Session open / close --------------------------------------------------
IOReturn n1c_open(BringupContext &ctx, bool ws, N1cRef *out) {
    if (!out) return kIOReturnBadArgument;
    *out = N1cRef{};
    if (!n1c_ensure_locks()) return kIOReturnNoMemory;

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    if (!native_s1b_latched() || !ctx.dev || !ctx.cp.inited) return kIOReturnNotReady;
    if (__atomic_load_n(&gBar0Conflict, __ATOMIC_ACQUIRE)) return kIOReturnNotPermitted;
    if (n1c_hung()) return kIOReturnAborted;

    // Bind global context and initialize VMID pool on first open.
    {
        ScopedLock vl(gVmidLock);
        if (!gCtx) {
            gCtx = &ctx;
            __atomic_store_n(&gWc, ctx.cp.wptr, __ATOMIC_RELEASE);
            static_assert(rdna4vmid::kGfxhubReserved ==
                              (rdna4vmid::kMesGfxhubVmidMask | (1u << kNativeVmid) | 1u),
                          "GFXHUB VMID pool must reserve kernel (0), MES (1..7), and WindowServer (8)");
            gVmidPool.init(&gfx_vmid_reached_cb, nullptr, rdna4vmid::kGfxhubReserved, nullptr);
            gUtcl2Quarantine.reset();
            ensure_fence_windows_locked();
            ensure_park_root_locked();
        }
    }

    Session *chosen = nullptr;
    uint32_t chosenSlot = kMaxSessions;
    uint32_t newId = 0u;

    {
        ScopedLock tbl(gSessionTableLock);
        const bool multi = n1c_multi_latched_on();
        auto ensureSlot = [&](uint32_t idx) -> Session * {
            if (idx == 0u) return &gSess;
            if (!gSlot[idx]) {
                Session *ns = static_cast<Session *>(IOMalloc(sizeof(Session)));
                if (!ns) return nullptr;
                bzero(ns, sizeof(Session));
                ns->lock = IOLockAlloc();
                if (!ns->lock) { IOFree(ns, sizeof(Session)); return nullptr; }
                ns->pagesInBlk = 4u;
                __atomic_store_n(&gSlot[idx], ns, __ATOMIC_RELEASE);
            }
            return gSlot[idx];
        };

        if (ws && gWsSlot < kMaxSessions) return kIOReturnExclusiveAccess;
        // Slot 0 is reserved for WindowServer whenever multi-session is enabled.
        const uint32_t start = (!ws && multi) ? 1u : 0u;
        const uint32_t limit = multi ? kMaxSessions : 1u;
        // A slot whose user queue could not be removed never gets one again. Take such a slot
        // only when no other is free, so one bad exit does not cost every later process its queue.
        for (uint32_t pass = 0u; pass < 2u && !chosen; ++pass) {
            for (uint32_t i = start; i < limit; ++i) {
                if (pass == 0u && gMesUmq.sessionSlotTombstoned(i)) continue;
                Session *cand = ensureSlot(i);
                if (!cand) return kIOReturnNoMemory;
                if (!cand->open) {
                    chosen = cand;
                    chosenSlot = i;
                    break;
                }
            }
        }
        if (!chosen) return kIOReturnExclusiveAccess;

        newId = gNextSessionId++;
        if (newId == 0u) newId = gNextSessionId++;

        // Reserve slot immediately under gSessionTableLock so no race claims it.
        chosen->open = true;
        chosen->slot = chosenSlot;
        __atomic_store_n(&chosen->id, newId, __ATOMIC_RELEASE);
        chosen->ws   = ws;
        if (ws) {
            __atomic_store_n(&gWsSlot, chosenSlot, __ATOMIC_RELEASE);
            __atomic_store_n(&gWsSessId, newId, __ATOMIC_RELEASE);
        }
        __atomic_fetch_add(&gActiveSessions, 1u, __ATOMIC_ACQ_REL);
    }

    IOLockLock(chosen->lock);
    chosen->ownerPid   = proc_selfpid();
    chosen->isApp      = false;
    __atomic_store_n(&chosen->poisoned, false, __ATOMIC_RELEASE);
    __atomic_store_n(&chosen->faulted, false, __ATOMIC_RELEASE);
    __atomic_store_n(&chosen->guilty, false, __ATOMIC_RELEASE);
    chosen->lastFaultAddr = 0ull;
    chosen->lastFaultProt = 0u;
    __atomic_store_n(&chosen->trapFaultCount, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&chosen->sqTrapAbortedSeq, 0ull, __ATOMIC_RELEASE);
    chosen->appKey     = 0ull;
    chosen->nblk       = 0u;
    chosen->pagesInBlk = 4u;
    chosen->ptPages    = 0u;
    chosen->nPtSpare   = 0u;
    chosen->nPtRetired = 0u;
    chosen->rootPa     = 0ull;
    chosen->tlbSeq     = 1ull;
    chosen->boundVmid  = 0u;
    chosen->lastGfxSeq = 0ull;
    chosen->lastKcqSeq = 0ull;
    chosen->lastSdmaSeq = 0ull;
    for (uint64_t &seq : chosen->sdmaSlotSeq) seq = 0ull;
    chosen->lastSdmaSubmitNs = 0ull;
    chosen->lastSdmaAccountedSeq = 0ull;
    chosen->sdmaDirectSlotMask = 0u;
    chosen->sdmaDirectVmid = 0u;
    bzero(chosen->umqPins, sizeof(chosen->umqPins));
    chosen->lastVcnSeq = 0ull;
    chosen->emittedVcn = 0ull;
    chosen->vcnFaultSeq = 0ull;
    chosen->emittedJpeg = 0ull;
    chosen->jpegFaultSeq = 0ull;
    chosen->vcnInstMask = 0u;
    garnet_vcn_ib_ring_reset(&chosen->videoIbRing);
    for (uint32_t sl = 0u; sl < kVideoIbSlots; ++sl) {
        for (uint32_t i = 0u; i < kVideoIbPages; ++i) chosen->videoIbPa[sl][i] = 0ull;
        chosen->videoProbPa[sl] = 0ull;
    }
    chosen->videoIbScratch = nullptr;
    chosen->videoIbPrevUsedWords = 0u;
    chosen->videoIbPrevTailWord = 0u;
    chosen->videoProbDirty = false;
    chosen->bufIbVram   = VRAMAllocation{};
    chosen->bufIbFlightSeq = 0ull;
    chosen->bufIbFlightId  = 0u;
    chosen->visBytes   = 0ull;
    chosen->hiBytes    = 0ull;
    chosen->gttBytes   = 0ull;
    chosen->hostBytes  = 0ull;
    chosen->prtMaps    = 0u;
    chosen->prtPages   = 0ull;
    __atomic_store_n(&chosen->accumulatedGpuTimeNs, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&chosen->lastSubmittedAbsTime, 0ull, __ATOMIC_RELEASE);
    chosen->seqnoMd        = nullptr;
    chosen->seqnoPage      = nullptr;
    chosen->timelineRoMd   = nullptr;
    chosen->timelineRoPage = nullptr;
    bzero(chosen->ctxUsed, sizeof(chosen->ctxUsed));
    bzero(chosen->fSlots, sizeof(chosen->fSlots));
    chosen->fWindowMc = (gFenceWinBaseMc != 0ull)
                            ? (gFenceWinBaseMc + static_cast<uint64_t>(chosenSlot) *
                                                     static_cast<uint64_t>(RDNA4N_FENCE_SLOTS) * kPage)
                            : 0ull;

    auto releaseSeqnoPage = [&]() {
        if (gWaitLock) {
            IOLockLock(gWaitLock);
            gSeqnoPages[chosenSlot] = nullptr;
            IOLockUnlock(gWaitLock);
        }
        if (chosen->seqnoMd) {
            chosen->seqnoMd->complete(kIODirectionInOut);
            chosen->seqnoMd->release();
            chosen->seqnoMd = nullptr;
        }
        chosen->seqnoPage = nullptr;
        if (chosen->timelineRoMd) {
            chosen->timelineRoMd->complete(kIODirectionInOut);
            chosen->timelineRoMd->release();
            chosen->timelineRoMd = nullptr;
        }
        chosen->timelineRoPage = nullptr;
    };

    auto abortOpenLocked = [&]() {
        releaseSeqnoPage();
        __atomic_store_n(&chosen->id, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(chosen->lock);
        ScopedLock tbl(gSessionTableLock);
        chosen->ws   = false;
        chosen->open = false;
        if (ws && gWsSlot == chosenSlot) {
            __atomic_store_n(&gWsSlot, kMaxSessions, __ATOMIC_RELEASE);
            __atomic_store_n(&gWsSessId, 0u, __ATOMIC_RELEASE);
        }
        __atomic_fetch_sub(&gActiveSessions, 1u, __ATOMIC_ACQ_REL);
    };

    // Allocate per-session isolated 4 KiB read-only WB seqno page (1 page per session).
    IOBufferMemoryDescriptor *seqMd = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
        RDNA4N_SEQNO_PAGE_BYTES, kPage);
    if (!seqMd) {
        abortOpenLocked();
        return kIOReturnNoMemory;
    }
    if (seqMd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        seqMd->release();
        abortOpenLocked();
        return kIOReturnNoMemory;
    }
    auto *seqPage = static_cast<rdna4n_session_seqno_page *>(seqMd->getBytesNoCopy());
    if (!seqPage) {
        seqMd->complete(kIODirectionInOut);
        seqMd->release();
        abortOpenLocked();
        return kIOReturnNoMemory;
    }
    garnet_seqno_page_init(seqPage, newId);
    chosen->seqnoMd   = seqMd;
    chosen->seqnoPage = seqPage;
    if (gWaitLock) {
        IOLockLock(gWaitLock);
        gSeqnoPages[chosenSlot] = seqPage;
        IOLockUnlock(gWaitLock);
    }
    n1c_session_seqno_publish_locked(chosen);

    // Allocate per-session isolated 4 KiB read-only timeline counter page.
    IOBufferMemoryDescriptor *tlRoMd = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared,
        sizeof(rdna4n_timeline_ro_page_t), kPage);
    if (!tlRoMd) {
        abortOpenLocked();
        return kIOReturnNoMemory;
    }
    if (tlRoMd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        tlRoMd->release();
        abortOpenLocked();
        return kIOReturnNoMemory;
    }
    auto *tlRoPage = static_cast<rdna4n_timeline_ro_page_t *>(tlRoMd->getBytesNoCopy());
    if (!tlRoPage) {
        tlRoMd->complete(kIODirectionInOut);
        tlRoMd->release();
        abortOpenLocked();
        return kIOReturnNoMemory;
    }
    garnet_timeline_ro_page_init(tlRoPage);
    chosen->timelineRoMd   = tlRoMd;
    chosen->timelineRoPage = tlRoPage;

    if (!session_alloc_tables(chosen)) {
        abortOpenLocked();
        return kIOReturnNoMemory;
    }

    {
        ScopedLock vp(gVramPoolLock);
        ensure_sq_trap_page_locked();
        pt_shadow_ensure_init_locked();
        PtMem mem{ chosen };
        chosen->rootPa = mem.alloc_page();
        if (chosen->rootPa != 0ull && n1c_sq_trap_on() && gSqTrapPagePa != 0ull) {
            // Map Page 0 (0x3E000) strictly RO+X (Valid | Readable | Executable; no Write)
            // into every client/UMQ VM. Page 1 (0x3F000) stays reserved for 0.4.1 TMA ring.
            const uint64_t trapLf = kPteValid | kPteRead | kPteExec;
            const PtSnap snap = mem.snapshot();
            const uint32_t trc = pt_map(chosen->rootPa, garnet_sq_trap::kSqTrapTbaVa, 1ull,
                                        gSqTrapPagePa, trapLf, mem, false);
            if (trc != kOk) {
                pt_unmap(chosen->rootPa, garnet_sq_trap::kSqTrapTbaVa, 1ull, mem);
                mem.rollback(snap, chosen->rootPa, garnet_sq_trap::kSqTrapTbaVa, 1ull);
                AMDGPU_LOG("native", "sq-trap: failed to map TBA page in slot=%u (rc=0x%x)", chosenSlot, trc);
            }
            storeFence();
        }
    }
    if (chosen->rootPa == 0ull) {
        session_free_tables(chosen);
        abortOpenLocked();
        return kIOReturnNoMemory;
    }

    if (ws) {
        uint32_t vmid = 0u;
        const IOReturn brc = vmid_bind_for_submit(chosen, &vmid);
        if (brc != kIOReturnSuccess) {
            pt_release_session_blocks(chosen, false);
            session_free_tables(chosen);
            abortOpenLocked();
            return brc;
        }
    }

    IOLockUnlock(chosen->lock);
    out->slot = chosenSlot;
    out->id   = newId;
    gTimelineMgr.attachSessionRoPage(make_session_token(*out), tlRoPage);
    return kIOReturnSuccess;
}

void n1c_unmap_for_close(const N1cRef &ref, IOUserClient *uc) {
    if (!uc || !apps_on()) return;
    uint32_t removed = 0u;
    for (uint32_t h = 1u; h < RDNA4N_MAX_BOS; ++h) {
        Session *s = session_acquire(ref);
        if (!s) break;
        IOMemoryDescriptor *vmd = (s->boUsed && s->bo && s->boUsed[h]) ? s->bo[h].vmd : nullptr;
        const bool isVis = (vmd != nullptr && s->bo[h].kind == kBoVis);
        const uint32_t rc = vmd ? static_cast<uint32_t>(vmd->getRetainCount()) : 0u;
        const uint32_t n = rdna4native::g4::unmap_attempts(true, isVis, vmd != nullptr, rc);
        if (n != 0u) vmd->retain();
        IOLockUnlock(s->lock);
        if (n == 0u) continue;
        for (uint32_t i = 0u; i < n; ++i) {
            IOMemoryMap *m = uc->removeMappingForDescriptor(vmd);
            if (!m) break;
            m->release();
            ++removed;
        }
        vmd->release();
    }
    if (removed != 0u) {
        RDNA4LOG("n1c: close slot %u: removed %u visible-VRAM CPU mapping(s)", ref.slot, removed);
    }
}

void n1c_close(const N1cRef &ref, const char *how) {
    Session *s = session_acquire(ref);
    if (!s) return;

    const bool wasWs = s->ws;
    const uint32_t slot = s->slot;
    const uint32_t sessId = s->id;

    // 1. Wait for this session's in-flight GFX/KCQ/SDMA work to retire before tearing down VM.
    const uint64_t drainDeadlineNs = n1c_busy_drain_deadline();
    IOReturn idleRc = own_wait(s, kWaitCapNs, drainDeadlineNs);
    // A successful queue reset reports a timeout to the original waiter. Only
    // release backing after checking the retirement watermarks and other engines.
    if (idleRc == kIOReturnTimeout && !n1c_hung() &&
        s->lastGfxSeq <= gfx_seq_read() && s->lastKcqSeq <= kcq_seq_read()) {
        idleRc = own_wait(s, kWaitCapNs, drainDeadlineNs);
    }
    bool mustLeak = n1c_hung() || (idleRc != kIOReturnSuccess);
    const uint64_t sessTok = (static_cast<uint64_t>(slot) << 32) | static_cast<uint64_t>(sessId);

    // 1b. Quiesce and release any SDMA user rings and MES UMQ queues owned by this session
    //     BEFORE parking VMID or freeing page tables, BOs, and GART fence slots.
    const bool hadUmq = garnet_umq_pin_array_any_active(s->umqPins, GARNET_UMQ_MAX_QUEUES_PER_SESSION);
    if (gCtx && gCtx->dev && sessId != 0u) {
        if (!gSdmaUserRings.releaseSession(*gCtx->dev, gCtx->gmc, sessTok)) {
            mustLeak = true;
        }
        if (!gMesUmq.releaseSession(*gCtx->dev, gCtx->gmc, gCtx->mes, sessTok,
                                    /*forceLeak=*/n1c_hung(),
                                    /*preserveLeakRecord=*/false,
                                    /*resetBeforeRemove=*/(idleRc != kIOReturnSuccess))) {
            mustLeak = true;
        }
    }
    if (hadUmq) {
        for (uint32_t q = 0u; q < GARNET_UMQ_MAX_QUEUES_PER_SESSION; ++q) {
            umq_unpin_slot_locked(s, q);
        }
        if (!mustLeak && flush_mes_vmids() != kIOReturnSuccess) {
            mustLeak = true;
        }
    }
    if (s->sdmaDirectSlotMask != 0u) {
        if (!wasWs && s->sdmaDirectVmid != 0u) {
            ScopedLock vl(gVmidLock);
            uint32_t mask = s->sdmaDirectSlotMask;
            while (mask != 0u) {
                if ((mask & 1u) != 0u) gVmidPool.endSubmit(s->sdmaDirectVmid);
                mask >>= 1u;
            }
        }
        s->sdmaDirectSlotMask = 0u;
        s->sdmaDirectVmid = 0u;
    }

    // 2. Release any VCN MMHUB VMID owned by this session; fail closed (leak) if busy/failed.
    if (gCtx && (s->emittedVcn != 0ull || s->emittedJpeg != 0ull)) {
        const kern_return_t vrel = vcn5::release_user_vmid(*gCtx, reinterpret_cast<uintptr_t>(s));
        if (vrel != kIOReturnSuccess) {
            mustLeak = true;
        }
    }

    // 4. Clear PRT intervals under gVramPoolLock before releasing tables.
    if (s->maps && s->vaOrder && s->rootPa != 0ull) {
        {
            ScopedLock vp(gVramPoolLock);
            PtMem mem{ s };
            for (uint32_t i = 0u; i < s->vaCount; ++i) {
                const VaEnt &e = s->maps[s->vaOrder[i]];
                if (va_ent_is_prt(e)) {
                    pt_unmap(s->rootPa, va_canonicalize(e.start), e.size >> kPageShift, mem);
                }
            }
        }
        (void)va_idx_remove_prt(s->maps, s->vaOrder, s->vaCount, s->vaFreeHint, s->vaHighWater);
        session_sync_prt(s);
    }

    // 5. Park/detach hardware VMID and flush TLB BEFORE releasing any BO or PT block.
    //    Acquire ScopedGfxOffGuard OUTSIDE gVmidLock so SmuSeq never nests inside gVmidLock.
    {
        auto finishPark = [&](bool guardOk) {
            ScopedLock vl(gVmidLock);
            const uint32_t boundVmid = s->boundVmid;
            const bool stillOwns = (boundVmid != 0u) &&
                (wasWs ? (boundVmid == kNativeVmid)
                       : (gVmidPool.ownerOf(boundVmid) == reinterpret_cast<uintptr_t>(s)));
            if (stillOwns && !mustLeak && gParkRootPa != 0ull) {
                if (!guardOk || program_root_locked(boundVmid, gParkRootPa) != kIOReturnSuccess) {
                    mustLeak = true;
                    if (!wasWs) (void)gVmidPool.quarantine(reinterpret_cast<uintptr_t>(s), boundVmid);
                } else if (!wasWs) {
                    uint32_t released = 0u;
                    (void)gVmidPool.forget(reinterpret_cast<uintptr_t>(s), false, released);
                }
            } else if (stillOwns && !wasWs) {
                (void)gVmidPool.quarantine(reinterpret_cast<uintptr_t>(s), boundVmid);
            } else if (!wasWs) {
                uint32_t released = 0u;
                (void)gVmidPool.forget(reinterpret_cast<uintptr_t>(s), false, released);
            }
            __atomic_store_n(&s->boundVmid, 0u, __ATOMIC_RELEASE);
        };
        if (gCtx && gCtx->dev && !mustLeak && gParkRootPa != 0ull) {
            ScopedGfxOffGuard gfxGuard(*gCtx->dev);
            finishPark(gfxGuard.ok());
        } else {
            finishPark(false);
        }
    }

    // 6. Release buffer-op IB scratch VRAM if allocated.
    if (s->bufIbVram.size != 0ull) {
        if (!mustLeak && gCtx) {
            ScopedLock vp(gVramPoolLock);
            gCtx->gmc.vram_alloc.free(s->bufIbVram);
            telemetry_v2_sync_vram(gCtx);
        }
        s->bufIbVram = VRAMAllocation{};
    }

    // 7. Reset GART user-fence slots and release (or quarantine/leak) every BO owned by this session.
    if (!mustLeak) {
        gart_reset_all_fence_slots(s);
    }
    const uint32_t relMode = mustLeak ? kRelLeak : kRelClosing;
    DetachedSysMem *detachedList = nullptr;
    uint32_t detachedCount = 0u;
    uint32_t detachedCap = 0u;
    session_release_all_bos(s, relMode, &detachedList, &detachedCount, &detachedCap);

    // 8. Release (or quarantine/leak) page-table blocks, heap tables, and per-session RO seqno page.
    pt_release_session_blocks(s, mustLeak);
    session_free_tables(s);
    if (gWaitLock) {
        IOLockLock(gWaitLock);
        gSeqnoPages[slot] = nullptr;
        IOLockUnlock(gWaitLock);
    }
    if (s->seqnoMd) {
        s->seqnoMd->complete(kIODirectionInOut);
        s->seqnoMd->release();
        s->seqnoMd = nullptr;
    }
    s->seqnoPage = nullptr;
    // Detach timeline RO page descriptor under s->lock, but complete/release it
    // strictly AFTER gTimelineMgr.drainSession(sessTok) unbinds and detaches the
    // page pointer outside s->lock.
    IOBufferMemoryDescriptor *tlRoMd = s->timelineRoMd;
    s->timelineRoMd   = nullptr;
    s->timelineRoPage = nullptr;

    // Invalidate s->id under s->lock (blocking session_acquire), then release the slot
    // (s->open/s->ws/gWsSlot) ONLY under gSessionTableLock so concurrent n1c_open()
    // cannot reuse the slot before teardown finishes.
    __atomic_store_n(&s->id, 0u, __ATOMIC_RELEASE);
    const int32_t closingPid = s->ownerPid;
    s->ownerPid = 0;
    __atomic_store_n(&s->accumulatedGpuTimeNs, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&s->lastSubmittedAbsTime, 0ull, __ATOMIC_RELEASE);
    IOLockUnlock(s->lock);

    // Complete persistent IODMACommand mappings & descriptors strictly OUTSIDE s->lock (Rank 1).
    detached_sys_release_list(detachedList, detachedCount, detachedCap);

    {
        ScopedLock tbl(gSessionTableLock);
        s->ws   = false;
        s->open = false;
        if (wasWs && gWsSlot == slot) {
            __atomic_store_n(&gWsSlot, kMaxSessions, __ATOMIC_RELEASE);
            __atomic_store_n(&gWsSessId, 0u, __ATOMIC_RELEASE);
        }
        if (gActiveSessions > 0u) __atomic_fetch_sub(&gActiveSessions, 1u, __ATOMIC_ACQ_REL);
    }

    // 9. AFTER own_wait + VMID park + TLB flush + s->lock unlock: drain any remaining timeline
    //    syncobj waiters/jobs/handles, detach & release the per-session timeline RO page, and
    //    flush same-task retired IOAccel VRAM pool entries.
    if (sessId != 0u) {
        gTimelineMgr.drainSession(sessTok);
    }
    if (tlRoMd) {
        tlRoMd->complete(kIODirectionInOut);
        tlRoMd->release();
    }
    if (closingPid > 0) {
        ioaccel_res::flush_recycle_pool_pid(closingPid);
    }

    if (mustLeak) {
        AMDGPU_LOG("native", "close slot=%u id=%u how=%s QUARANTINED/LEAKED (idleRc=0x%x hung=%u)",
                   slot, sessId, how ? how : "?", idleRc, n1c_hung() ? 1u : 0u);
    }
    (void)n1c_reclaim_quarantined_vmids();
}

void n1c_shutdown() {
    ioaccel_res::shutdown();
    n1c_utcl2_shutdown();
    if (!gSessionTableLock) return;
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        N1cRef ref {};
        {
            ScopedLock tbl(gSessionTableLock);
            if (gSlot[i] && gSlot[i]->open) {
                ref.slot = i;
                ref.id   = gSlot[i]->id;
            }
        }
        if (ref.id != 0u) n1c_close(ref, "shutdown");
    }
    if (gCtx) {
        ScopedLock vp(gVramPoolLock);
        s3_evict_discard_locked();
        __atomic_store_n(&rdna4native::s1c::gPtShadowPool, nullptr, __ATOMIC_RELEASE);
        gPtShadowStorage.destroy();
        if (!n1c_hung()) {
            deferred_frees_drain_locked(~0ull, ~0ull);
            for (uint32_t i = 0u; i < gPtN; ++i) {
                if (gPt[i].size != 0ull) {
                    gCtx->gmc.vram_alloc.free(gPt[i]);
                    gPt[i] = VRAMAllocation{};
                }
            }
            gPtN = 0u;
            gPtFreeN = 0u;
            if (gParkRootVram.size != 0ull) {
                gCtx->gmc.vram_alloc.free(gParkRootVram);
                gParkRootVram = VRAMAllocation{};
                gParkRootPa = 0ull;
            }
            if (gSqTrapPageVram.size != 0ull) {
                gCtx->gmc.vram_alloc.free(gSqTrapPageVram);
                gSqTrapPageVram = VRAMAllocation{};
                gSqTrapPagePa = 0ull;
            }
        }
    }
    gHdpInvTracker.reset();
    gCtx = nullptr;
}

// ---- User-client query & context selectors ---------------------------------
IOReturn n1c_hello(const N1cRef &ref, uint64_t clientAbi, uint64_t clientFlags, uint64_t out[4]) {
    if (!out) return kIOReturnBadArgument;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (clientAbi != RDNA4N_ABI_VERSION || (clientFlags & ~static_cast<uint64_t>(RDNA4N_HELLO_F_MINOR)) != 0ull) {
        IOLockUnlock(s->lock);
        return (clientAbi != RDNA4N_ABI_VERSION) ? kIOReturnUnsupported : kIOReturnBadArgument;
    }
    const bool reportMinor = (clientFlags & RDNA4N_HELLO_F_MINOR) != 0ull;
    out[0] = reportMinor
                 ? (static_cast<uint64_t>(RDNA4N_ABI_VERSION) | (static_cast<uint64_t>(RDNA4N_ABI_MINOR) << 16))
                 : static_cast<uint64_t>(RDNA4N_ABI_VERSION);
    out[1] = kN1cKextBuild;
    out[2] = RDNA4N_MAX_IBS;
    out[3] = s->boundVmid ? s->boundVmid : kNativeVmid;
    IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

IOReturn n1c_query_info(const N1cRef &ref, rdna4n_info *o, uint64_t *chipInfo) {
    if (!o) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (!gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return kIOReturnNotReady;
    }

    bzero(o, sizeof(*o));
    const auto &dev = *gCtx->dev;
    const auto &gmc = gCtx->gmc;
    const auto &gfx = gCtx->gfx;
    const auto gcVer = dev.ip.getVersion(IPBlock::GC);

    uint64_t visFree = 0ull, hiFree = 0ull;
    n1c_vram_free_bytes_excl(*gCtx, &visFree, &hiFree);
    const GttLimits gttLim = gtt_limits(host_physmem_bytes(), s->ws);

    char callerProc[MAXCOMLEN + 1] {};
    garnet_webkit::current_proc_name(callerProc, sizeof(callerProc));

    o->abi_version    = RDNA4N_ABI_VERSION;
    o->kext_build     = kN1cKextBuild;
    o->vmid           = s->boundVmid ? s->boundVmid : kNativeVmid;
    o->gb_addr_config = gfx.gb_addr_config_raw;
    o->gc_version     = (static_cast<uint32_t>(gcVer.major) << 16) |
                        (static_cast<uint32_t>(gcVer.minor) << 8) |
                        static_cast<uint32_t>(gcVer.rev);
    o->ring_size_dw   = gCtx->cp.ring_size_dwords;
    o->max_ibs        = RDNA4N_MAX_IBS;
    o->vram_vis_total = gmc.vram_alloc.size();
    o->vram_vis_free  = visFree;
    o->vram_hi_total  = gmc.vram_alloc_hi.size();
    o->vram_hi_free   = hiFree;
    o->gtt_cap        = gttLim.cap;
    {
        ScopedLock pool(gVramPoolLock);
        o->gtt_used = rdna4native::g2::gtt_reported_used(gSysHeldBytes, gSysPendingBytes, gttLim.cap);
    }
    o->gtt_max_bo     = gttLim.maxBo;
    o->pt_cap         = kPtCap;
    o->pt_used        = static_cast<uint64_t>(s->ptPages) * kPage;
    o->seq_emitted    = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    o->seq_retired    = gfx_seq_read();
    n1c_hdp_invalidate_ring(kHdpRingGfx, o->seq_retired);
    o->va_low_first   = kVaFirst;
    o->va_low_last    = 0x00007FFFFFFFFFFFull;
    o->va_high_first  = 0xFFFF800000000000ull;
    o->va_high_last   = 0xFFFFFFFFFFFFFFFFull;
    o->max_bos        = RDNA4N_MAX_BOS;
    o->fence_slots    = RDNA4N_FENCE_SLOTS;

    const bool hasTimestamp =
        dev.ip.isResolved(IPBlock::SMUIO, SMUIORegs::GOLDEN_TSC_BASE_IDX) &&
        amdgpu::timestamp::regs_in_rmmio(
            dev.ip.getBase(IPBlock::SMUIO, SMUIORegs::GOLDEN_TSC_BASE_IDX),
            dev.rmmioSize);
    uint32_t infoFlags = RDNA4N_INFO_BUFFER_OPS |
                         RDNA4N_CAP_VM_PRT      |
                         RDNA4N_CAP_CHIP_INFO;
    if (hasTimestamp) infoFlags |= RDNA4N_CAP_TIMESTAMP;
    if (n1c_hung()) infoFlags |= RDNA4N_INFO_HUNG;
    if (native_s1b_state().positivePass) infoFlags |= RDNA4N_INFO_S1B_POSITIVE;
    if (native_s1b_latched()) infoFlags |= RDNA4N_INFO_NATIVE_BOOT;
    if (n1c_dcc_on()) infoFlags |= RDNA4N_CAP_GFX12_DCC;
    if (n1c_async_compute_on()) infoFlags |= RDNA4N_CAP_ASYNC_COMPUTE;
    if (vcn5::submit_mask(*gCtx) != 0u) {
        infoFlags |= RDNA4N_CAP_VCN_UNIFIED | RDNA4N_CAP_VCN5_MULTI_SUBMIT;
    }
    if (vcn5::jpeg_submit_mask(*gCtx) != 0u) {
        infoFlags |= RDNA4N_CAP_VCN_JPEG;
    }
    if (garnet_accel_link::ready() && !n1c_hung()) infoFlags |= RDNA4N_INFO_READY;
    if (rdna4disp_is_armed()) infoFlags |= RDNA4N_INFO_DISPLAY_ACTIVE;
    if (n1c_kill_switch()) infoFlags |= RDNA4N_INFO_KILL_SWITCH;
    if (vcn5::vt_enabled()) infoFlags |= RDNA4N_INFO_VT_ENABLED;
    if (vcn5::vt_proc_denied(callerProc, s->ws)) infoFlags |= RDNA4N_INFO_VT_DENIED;
    if (gSdmaUserRings.activeSlots() > 0u) infoFlags |= RDNA4N_CAP_ASYNC_SDMA;
    if (s->seqnoMd != nullptr) infoFlags |= RDNA4N_CAP_SEQNO_RO_PAGE;
    if (gTimelineMgr.isReady()) infoFlags |= RDNA4N_CAP_TIMELINE_SYNCOBJ;
    if (gSdmaUserRings.activeSlots() > 0u && gTimelineMgr.isReady()) {
        infoFlags |= RDNA4N_CAP_SDMA_TIMELINE;
    }
    if (!s->ws && gMesUmq.isReady()) infoFlags |= RDNA4N_CAP_MES_UMQ;
    if (ioaccel_res::is_cap_advertised()) infoFlags |= RDNA4N_CAP_IOACCEL_RES;
    infoFlags |= RDNA4N_CAP_VRAM_PRESSURE;
    o->flags = infoFlags;

    const uint64_t wc = __atomic_load_n(&gWc, __ATOMIC_ACQUIRE);
    o->reserved[0] = static_cast<uint32_t>(wc & 0xFFFFFFFFull);
    o->reserved[1] = static_cast<uint32_t>(wc >> 32);
    o->reserved[2] = RDNA4N_ABI_MINOR;
    const uint64_t vramCap = app_vram_cap_bytes();
    const uint64_t visCap  = app_vis_cap_bytes();
    const uint64_t held    = __atomic_load_n(&gAppVramHeld, __ATOMIC_RELAXED);
    const uint64_t visHeld = __atomic_load_n(&gAppVisHeld, __ATOMIC_RELAXED);
    const uint64_t avail   = rdna4native::g4::app_budget_avail(
        vramCap, held, visCap, visHeld, visFree, hiFree);
    if (!s->ws && multi_on()) {
        o->reserved[RDNA4N_INFO_R_BUDGET_FLAGS]    = RDNA4N_BUDGET_VALID | (s->isApp ? RDNA4N_BUDGET_APP : 0u);
        o->reserved[RDNA4N_INFO_R_BUDGET_CAP_LO]   = static_cast<uint32_t>(vramCap & 0xFFFFFFFFull);
        o->reserved[RDNA4N_INFO_R_BUDGET_CAP_HI]   = static_cast<uint32_t>(vramCap >> 32);
        o->reserved[RDNA4N_INFO_R_BUDGET_AVAIL_LO] = static_cast<uint32_t>(avail & 0xFFFFFFFFull);
        o->reserved[RDNA4N_INFO_R_BUDGET_AVAIL_HI] = static_cast<uint32_t>(avail >> 32);
    }

    const uint32_t prevPressure = __atomic_load_n(&gVramPressureLevel, __ATOMIC_ACQUIRE);
    const GarnetVramPressureEval pe = garnet_vram_pressure_eval(
        prevPressure, o->vram_vis_total, visFree, o->vram_hi_total, hiFree, vramCap, s->ws);
    __atomic_store_n(&gVramPressureLevel, pe.level, __ATOMIC_RELEASE);
    o->vram_pressure_level         = pe.level;
    o->vram_pressure_util_permille = pe.util_permille;
    o->vram_free_bytes             = pe.free_bytes;
    o->vram_budget_bytes           = pe.budget_bytes;
    o->reserved_v2                 = 0ull;

    if (chipInfo) {
        const auto cuGeom = asic_active_cus(dev.pciDeviceId, dev.pciRevId,
                                            gfx.num_active_cus, gfx.active_cu_bitmap);
        chipInfo[0] = dev.pciDeviceId;
        chipInfo[1] = dev.pciRevId;
        chipInfo[2] = cuGeom.count;
        chipInfo[3] = dev.vramSizeBytes;
        for (uint32_t se = 0u; se < 4u; ++se) {
            chipInfo[4u + se] = cuGeom.se_masks[se];
        }
    }

    IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

IOReturn n1c_query_video(const N1cRef &ref, rdna4n_video_info *out) {
    if (!out) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (!gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return kIOReturnNotReady;
    }

    bzero(out, sizeof(*out));
    const uint32_t probeSt = __atomic_load_n(&gCtx->vcn.probeStatus, __ATOMIC_ACQUIRE);
    const uint32_t mask = vcn5::submit_mask(*gCtx);
    out->vcn_fw_version = gCtx->fw.vcnVersion;
    uint32_t numInst = 0u;
    uint32_t codecDis = 0u;
    uint32_t vFlags = ((probeSt & vcn5::kProbeDpg) != 0u) ? RDNA4N_VIDEO_DPG : 0u;
    if (mask != 0u) {
        vFlags |= RDNA4N_VIDEO_MULTI_SUBMIT;
    }
    for (uint32_t i = 0u; i < 2u; ++i) {
        if ((mask & (1u << i)) == 0u) continue;
        const auto &instance = gCtx->dev->vcnDiscovery.instances[i];
        out->vcn_ip_version = (static_cast<uint32_t>(instance.ip.major) << 16) |
                              (static_cast<uint32_t>(instance.ip.minor) << 8) |
                              static_cast<uint32_t>(instance.ip.revision);
        codecDis |= instance.codecDisableMask;
        if ((vcn5::kValidatedUserEngines & (1u << 3)) != 0u &&
            (instance.directionDisableMask & 0x40u) == 0u) {
            vFlags |= RDNA4N_VIDEO_DECODE;
        }
        if ((vcn5::kValidatedUserEngines & (1u << 2)) != 0u &&
            (instance.directionDisableMask & 0x80u) == 0u) {
            vFlags |= RDNA4N_VIDEO_ENCODE;
        }
        ++numInst;
    }
    out->vcn_num_instances      = numInst;
    out->vcn_codec_disable_mask = codecDis;
    out->vcn_flags              = vFlags;
    IOLockUnlock(s->lock);
    return mask != 0u ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn n1c_query_timestamp(const N1cRef &ref, uint64_t *ticksOut) {
    if (!ticksOut) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    IOLockUnlock(s->lock);
    if (!gCtx || !gCtx->dev) {
        return kIOReturnNotReady;
    }

    const auto &dev = *gCtx->dev;
    ScopedGfxOffGuard gfxGuard(dev);
    if (!gfxGuard.ok()) {
        return gfxGuard.status();
    }
    const uint32_t smuioSeg1 = dev.ip.isResolved(IPBlock::SMUIO, 1) ? dev.ip.getBase(IPBlock::SMUIO, 1) : 0u;
    const auto res = amdgpu::timestamp::read_gpu_timestamp_64(
        dev.rmmio != nullptr && !gCtx->hwSuspended,
        n1c_hung(),
        dev.graphicsPowerQuarantined(),
        smuioSeg1,
        dev.rmmioSize,
        [&dev](uint32_t reg) -> uint32_t { return RREG32(dev, reg); });

    if (res.status != amdgpu::timestamp::Status::Ok) {
        return (res.status == amdgpu::timestamp::Status::DeviceHung) ? kIOReturnTimeout : kIOReturnNotReady;
    }
    *ticksOut = res.ticks;
    return kIOReturnSuccess;
}

IOReturn n1c_read_regs(const N1cRef &ref, uint64_t off, uint64_t count, uint64_t instance, uint32_t *out) {
    if (!out || count < 1ull || count > 16ull || instance != 0xFFFFFFFFull) {
        return kIOReturnBadArgument;
    }
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const bool allowed = rdna4native::g4::app_call_allowed(s->isApp, rdna4native::g4::kCallReadRegs);
    IOLockUnlock(s->lock);
    if (!allowed) {
        return kIOReturnNotPrivileged;
    }
    if (!gCtx || !gCtx->dev || !gCtx->dev->rmmio) {
        return kIOReturnNotReady;
    }

    const auto &dev = *gCtx->dev;
    const auto &mmhub = gCtx->gmc.mmhub;
    const uint64_t mmhubBase = (mmhub.inited && dev.ip.isResolved(mmhub.ip))
                                   ? dev.ip.getBase(mmhub.ip, mmhub.base_idx)
                                   : 0ull;
    const bool mmhubOk = garnet_mmhub_diag_regs_allowed(
                             mmhubBase,
                             mmhub.vm_invalidate_eng0_sem,
                             mmhub.vm_invalidate_eng0_req,
                             mmhub.vm_invalidate_eng0_ack,
                             mmhub.eng_distance,
                             off, count) != 0;
    if ((!regs_allowed(off, count) && !mmhubOk) ||
        off > 0xFFFFFFFFull ||
        (off + count) * 4ull > static_cast<uint64_t>(dev.rmmioSize)) {
        return kIOReturnBadArgument;
    }

    ScopedGfxOffGuard gfxGuard(dev);
    if (!gfxGuard.ok()) {
        return gfxGuard.status();
    }
    for (uint64_t i = 0ull; i < count; ++i) {
        out[i] = RREG32(dev, static_cast<uint32_t>(off + i));
    }
    return kIOReturnSuccess;
}

IOReturn n1c_ctx(const N1cRef &ref, const rdna4n_ctx *in, rdna4n_ctx *out) {
    if (!in || !out) return kIOReturnBadArgument;
    bzero(out, sizeof(*out));
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;

    IOReturn rc = kIOReturnBadArgument;
    if (in->op == RDNA4N_CTX_OP_ALLOC) {
        const uint32_t id = lowest_free(s->ctxUsed, 1u, RDNA4N_MAX_CTX);
        if (id == 0u) {
            rc = kIOReturnNoResources;
        } else {
            s->ctxUsed[id] = 1u;
            out->op = id;
            out->flags = 0u;
            rc = kIOReturnSuccess;
        }
    } else if (in->op == RDNA4N_CTX_OP_FREE) {
        if (!id_live(s->ctxUsed, RDNA4N_MAX_CTX, in->ctx_id)) {
            rc = kIOReturnNotFound;
        } else {
            s->ctxUsed[in->ctx_id] = 0u;
            rc = kIOReturnSuccess;
        }
    } else if (in->op == RDNA4N_CTX_OP_QUERY_STATE2) {
        if (!id_live(s->ctxUsed, RDNA4N_MAX_CTX, in->ctx_id)) {
            rc = kIOReturnNotFound;
        } else {
            uint64_t st = 0ull;
            if (s->poisoned || s->faulted || n1c_hung()) {
                st |= RDNA4N_CTX_QUERY2_RESET;
                if (s->guilty || s->faulted) st |= RDNA4N_CTX_QUERY2_GUILTY;
            }
            out->op    = static_cast<uint32_t>(st & 0xFFFFFFFFull);
            out->flags = static_cast<uint32_t>(st >> 32);
            rc = kIOReturnSuccess;
        }
    }

    IOLockUnlock(s->lock);
    return rc;
}

// ---- 4-level GFX12 GemVa (MAP / UNMAP / CLEAR / REPLACE + PRT sparse) ------
IOReturn n1c_gem_va(const N1cRef &ref, const rdna4n_gem_va *in) {
    if (!in) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    const VaReq q = gemva_check(in->operation, in->handle, in->_pad, in->flags,
                                in->va_address, in->offset_in_bo, in->map_size,
                                in->vm_timeline_point, in->vm_timeline_syncobj_out,
                                in->num_syncobj_handles, in->input_fence_syncobj_handles);
    if (q.rc != kOk) return static_cast<IOReturn>(q.rc);

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;

    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        return gateRc;
    }

    const bool prt = (in->flags & RDNA4N_VM_PAGE_PRT) != 0u;
    const uint64_t pages = in->map_size >> kPageShift;
    const uint64_t vaCanon = va_canonicalize(q.stripped);
    const bool hugeOn = n1c_hugepage_on();

    Bo *bp = nullptr;
    if (in->operation != RDNA4N_VA_OP_CLEAR && !prt) {
        if (in->handle == 0u || in->handle >= RDNA4N_MAX_BOS || !s->boUsed[in->handle]) {
            IOLockUnlock(s->lock);
            return kIOReturnNotFound;
        }
        bp = &s->bo[in->handle];
        if (!range_in_bo(in->offset_in_bo, in->map_size, bp->size)) {
            IOLockUnlock(s->lock);
            return kIOReturnBadArgument;
        }
    }

    auto onDelta = [s](uint32_t h, int32_t d) {
        if (h > 0u && h < RDNA4N_MAX_BOS && s->boUsed[h]) {
            if (d > 0) s->bo[h].mapCount += static_cast<uint32_t>(d);
            else if (d < 0 && s->bo[h].mapCount >= static_cast<uint32_t>(-d)) {
                s->bo[h].mapCount -= static_cast<uint32_t>(-d);
            }
        }
    };

    auto unmapPages = [&]() -> uint32_t {
        PtMem mem{ s };
        uint32_t urc = kOk;
        {
            ScopedLock vp(gVramPoolLock);
            urc = pt_unmap_tx(s->rootPa, vaCanon, pages, mem);
            storeFence();
            if (urc != kOk) mem.hold_rollback();
        }
        if (urc != kOk) session_settle_rollback(s, mem);
        return urc;
    };

    IOReturn rc = kIOReturnSuccess;
    bool needFlush = false;

    if (in->operation == RDNA4N_VA_OP_MAP) {
        if (va_idx_overlap(s->maps, s->vaOrder, s->vaCount, q.stripped, in->map_size) >= 0) {
            IOLockUnlock(s->lock);
            return kIOReturnExclusiveAccess;
        }
        if (s->vaCount >= kMaxMaps) {
            IOLockUnlock(s->lock);
            return kIOReturnNoResources;
        }

        uint32_t ptRc = kOk;
        PtMem mem{ s };
        {
            ScopedLock vp(gVramPoolLock);
            if (prt) {
                const uint64_t prtLeaf = gmc_vm_pte_flags(0ull, true);
                ptRc = pt_fill_tx(s->rootPa, vaCanon, pages, prtLeaf, mem);
            } else if (bp->kind == kBoVis || bp->kind == kBoHi) {
                const uint64_t lf = leaf_flags(in->flags, bp->uc != 0u, false, bp->dcc != 0u);
                const uint64_t basePa = pa_of_mc(bp->mc) + in->offset_in_bo;
                mem.mayRetire = true;
                ptRc = pt_map_tx(s->rootPa, vaCanon, pages, basePa, lf, mem, hugeOn);
            } else {
                const uint32_t effFlags = (bp->kind == kBoHost) ? host_vm_flags(in->flags, bp->hro != 0u) : in->flags;
                const uint64_t lf = leaf_flags(effFlags, bp->uc != 0u, true, false);
                const uint64_t firstPage = in->offset_in_bo >> kPageShift;
                ptRc = pt_map_pages_tx(s->rootPa, vaCanon, pages, bp->hpages + firstPage, lf, mem);
            }
            storeFence();
            if (ptRc != kOk) mem.hold_rollback();
        }
        if (ptRc != kOk) {
            session_settle_rollback(s, mem);
            IOLockUnlock(s->lock);
            return static_cast<IOReturn>(ptRc);
        }

        const uint32_t slot = va_idx_alloc_slot(s->maps, kMaxMaps, s->vaFreeHint);
        const uint32_t effFlags = (!prt && bp && bp->kind == kBoHost)
            ? host_vm_flags(in->flags, bp->hro != 0u)
            : in->flags;
        const VaEnt ne { q.stripped, in->map_size, prt ? 0ull : in->offset_in_bo, prt ? 0u : in->handle, effFlags };
        va_idx_insert_at(s->maps, s->vaOrder, s->vaCount, s->vaHighWater, slot, ne);
        vram_low_va_reserve_fixed(s->lowVa, q.stripped, in->map_size);
        if (!prt && bp) ++bp->mapCount;
        session_sync_prt(s);
        session_invalidate_exec_hints(s);
        needFlush = true;
    } else if (in->operation == RDNA4N_VA_OP_UNMAP) {
        if (garnet_umq_pin_array_overlaps_range(s->umqPins, GARNET_UMQ_MAX_QUEUES_PER_SESSION,
                                                q.stripped, in->map_size)) {
            IOLockUnlock(s->lock);
            return kIOReturnBusy;
        }
        const uint32_t targetHandle = prt ? 0u : in->handle;
        const int slot = va_idx_find_exact(s->maps, s->vaOrder, s->vaCount, targetHandle, q.stripped, in->map_size);
        if (slot < 0) {
            IOLockUnlock(s->lock);
            return kIOReturnNotFound;
        }
        const IOReturn wrc = own_wait(s, kWaitCapNs, n1c_busy_drain_deadline());
        if (wrc != kIOReturnSuccess) {
            IOLockUnlock(s->lock);
            return wrc;
        }
        const uint32_t urc = unmapPages();
        if (urc != kOk) {
            IOLockUnlock(s->lock);
            return static_cast<IOReturn>(urc);
        }
        const uint32_t pos = va_idx_lower_bound(s->maps, s->vaOrder, s->vaCount, q.stripped);
        if (pos < s->vaCount && s->vaOrder[pos] == static_cast<uint16_t>(slot)) {
            va_idx_erase_pos(s->maps, s->vaOrder, s->vaCount, s->vaFreeHint, pos);
        }
        vram_low_va_release_range(s->lowVa, q.stripped, in->map_size);
        if (!prt && bp && bp->mapCount > 0u) --bp->mapCount;
        session_sync_prt(s);
        session_invalidate_exec_hints(s);
        needFlush = true;
    } else if (in->operation == RDNA4N_VA_OP_CLEAR) {
        if (garnet_umq_pin_array_overlaps_range(s->umqPins, GARNET_UMQ_MAX_QUEUES_PER_SESSION,
                                                q.stripped, in->map_size)) {
            IOLockUnlock(s->lock);
            return kIOReturnBusy;
        }
        const VaRangePlan plan = va_idx_range_plan(s->maps, kMaxMaps, s->vaOrder, s->vaCount, q.stripped, in->map_size);
        if (!va_clear_fits(plan)) {
            IOLockUnlock(s->lock);
            return kIOReturnNoResources;
        }
        if (plan.overlapping > 0u) {
            const IOReturn wrc = own_wait(s, kWaitCapNs, n1c_busy_drain_deadline());
            if (wrc != kIOReturnSuccess) {
                IOLockUnlock(s->lock);
                return wrc;
            }
            const uint32_t urc = unmapPages();
            if (urc != kOk) {
                IOLockUnlock(s->lock);
                return static_cast<IOReturn>(urc);
            }
            (void)va_idx_carve(s->maps, kMaxMaps, s->vaOrder, s->vaCount, s->vaFreeHint, s->vaHighWater,
                               q.stripped, in->map_size, onDelta);
            vram_low_va_release_range(s->lowVa, q.stripped, in->map_size);
            session_sync_prt(s);
            session_invalidate_exec_hints(s);
            needFlush = true;
        }
    } else if (in->operation == RDNA4N_VA_OP_REPLACE) {
        if (garnet_umq_pin_array_overlaps_range(s->umqPins, GARNET_UMQ_MAX_QUEUES_PER_SESSION,
                                                q.stripped, in->map_size)) {
            IOLockUnlock(s->lock);
            return kIOReturnBusy;
        }
        const VaRangePlan plan = va_idx_range_plan(s->maps, kMaxMaps, s->vaOrder, s->vaCount, q.stripped, in->map_size);
        if (!va_replace_fits(plan)) {
            IOLockUnlock(s->lock);
            return kIOReturnNoResources;
        }
        if (plan.overlapping > 0u) {
            const IOReturn wrc = own_wait(s, kWaitCapNs, n1c_busy_drain_deadline());
            if (wrc != kIOReturnSuccess) {
                IOLockUnlock(s->lock);
                return wrc;
            }
        }
        uint32_t ptRc = kOk;
        PtMem mem{ s };
        {
            ScopedLock vp(gVramPoolLock);
            if (prt) {
                const uint64_t prtLeaf = gmc_vm_pte_flags(0ull, true);
                ptRc = pt_fill_tx(s->rootPa, vaCanon, pages, prtLeaf, mem);
            } else if (bp->kind == kBoVis || bp->kind == kBoHi) {
                const uint64_t lf = leaf_flags(in->flags, bp->uc != 0u, false, bp->dcc != 0u);
                const uint64_t basePa = pa_of_mc(bp->mc) + in->offset_in_bo;
                mem.mayRetire = true;
                ptRc = pt_replace_tx(s->rootPa, vaCanon, pages, basePa, lf, mem, hugeOn);
            } else {
                const uint32_t effFlags = (bp->kind == kBoHost) ? host_vm_flags(in->flags, bp->hro != 0u) : in->flags;
                const uint64_t lf = leaf_flags(effFlags, bp->uc != 0u, true, false);
                const uint64_t firstPage = in->offset_in_bo >> kPageShift;
                ptRc = pt_replace_pages_tx(s->rootPa, vaCanon, pages, bp->hpages + firstPage, lf, mem);
            }
            storeFence();
            if (ptRc != kOk) mem.hold_rollback();
        }
        if (ptRc != kOk) {
            session_settle_rollback(s, mem);
            IOLockUnlock(s->lock);
            return static_cast<IOReturn>(ptRc);
        }
        const uint32_t effFlags = (!prt && bp && bp->kind == kBoHost)
            ? host_vm_flags(in->flags, bp->hro != 0u)
            : in->flags;
        const VaEnt ne { q.stripped, in->map_size, prt ? 0ull : in->offset_in_bo, prt ? 0u : in->handle, effFlags };
        (void)va_idx_replace_apply(s->maps, kMaxMaps, s->vaOrder, s->vaCount, s->vaFreeHint, s->vaHighWater,
                                   ne, onDelta);
        vram_low_va_release_range(s->lowVa, q.stripped, in->map_size);
        vram_low_va_reserve_fixed(s->lowVa, q.stripped, in->map_size);
        session_sync_prt(s);
        session_invalidate_exec_hints(s);
        needFlush = true;
    }

    if (needFlush) {
        rc = session_flush_if_bound(s);
        if (s->nPtRetired != 0u) PtMem::settle_retired(s, session_tables_unreachable(s, rc));
    }
    IOLockUnlock(s->lock);
    return rc;
}

// ---- S3 / Runtime PM lifecycle hooks ---------------------------------------
void n1c_pm_set_runtime_wake(N1cPmWakeFn fn, void *ctx) {
    __atomic_store_n(&gPmWakeCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gPmWakeFn, fn, __ATOMIC_RELEASE);
}

void n1c_pm_activity_snapshot(const BringupContext *ctx, uint32_t *computeBusy,
                              uint32_t *vcnBusy, uint32_t *otherBusy) {
    const uint64_t kcqE = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
    const uint64_t kcqR = kcq_seq_read();
    const uint64_t gfxE = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    const uint64_t gfxR = gfx_seq_read();
    const uint32_t umqActive = gMesUmq.activeCount();

    if (computeBusy) *computeBusy = (kcqE > kcqR) ? static_cast<uint32_t>(kcqE - kcqR) : 0u;
    if (otherBusy) {
        const uint32_t gfxPending = (gfxE > gfxR) ? static_cast<uint32_t>(gfxE - gfxR) : 0u;
        *otherBusy = (gfxPending > (0xFFFFFFFFu - umqActive)) ? 0xFFFFFFFFu : (gfxPending + umqActive);
    }
    if (vcnBusy) {
        *vcnBusy = (ctx != nullptr && amdgpu::vcn5::is_active(*ctx)) ? 1u : 0u;
    }
}

void n1c_pm_wake_waiters() {
    IOLock *lk = __atomic_load_n(&gPmWaitLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);
    IOLockWakeup(lk, &gPmBarrier, /*oneThread=*/false);
    IOLockUnlock(lk);
}

IOReturn n1c_pm_wait_for_open() {
    if (!ensure_n1c_lock_once(&gPmWaitLock)) {
        IOSleep(5);
        return kIOReturnSuccess;
    }
    IOLock *lk = __atomic_load_n(&gPmWaitLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        IOSleep(5);
        return kIOReturnSuccess;
    }
    IOLockLock(lk);
    const auto ph = gPmBarrier.phase();
    if (ph == garnets3::BarrierPhase::Draining || ph == garnets3::BarrierPhase::Suspended) {
        AbsoluteTime dl {};
        clock_interval_to_deadline(500u, kMillisecondScale, &dl);
        const int wr = IOLockSleepDeadline(lk, &gPmBarrier, dl, THREAD_ABORTSAFE);
        IOLockUnlock(lk);
        return (wr == THREAD_INTERRUPTED) ? kIOReturnAborted : kIOReturnSuccess;
    }
    IOLockUnlock(lk);
    return kIOReturnSuccess;
}

IOReturn n1c_pm_begin_suspend(BringupContext &ctx, uint32_t drainTimeoutMs) {
    return n1c_pm_begin_suspend(ctx, drainTimeoutMs, /*waitWhileBusy=*/true);
}

IOReturn n1c_pm_begin_suspend(BringupContext &ctx, uint32_t drainTimeoutMs, bool waitWhileBusy) {
    if (!gPmBarrier.begin_drain()) return kIOReturnBusy;

    const uint64_t deadlineNs = n1c_now_ns() + static_cast<uint64_t>(drainTimeoutMs) * 1000000ull;
    while (gPmBarrier.in_flight() != 0u) {
        if (n1c_now_ns() >= deadlineNs) {
            (void)gPmBarrier.abort_drain();
            n1c_pm_wake_waiters();
            return kIOReturnTimeout;
        }
        IOSleep(1);
    }

    if (n1c_hung()) {
        (void)gPmBarrier.abort_drain();
        n1c_pm_wake_waiters();
        return kIOReturnAborted;
    }

    // Drain GFX, KCQ, and VCN queues while barrier prevents new user submits. Jobs already
    // queued may need longer than one capped wait: a system sleep lets them finish.
    const uint64_t busyDeadlineNs = waitWhileBusy ? n1c_busy_drain_deadline() : 0ull;
    const uint64_t drainNs = static_cast<uint64_t>(drainTimeoutMs) * 1000000ull;
    const uint64_t gfxTarget = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    if (gfxTarget > gfx_seq_read()) {
        uint64_t retired = 0ull;
        const IOReturn rc = waitWhileBusy
            ? ring_drain(false, gfxTarget, busyDeadlineNs, /*suspending=*/true)
            : wait_gfx_seq(gfxTarget, drainNs, &retired);
        if (rc != kIOReturnSuccess) {
            (void)gPmBarrier.abort_drain();
            n1c_pm_wake_waiters();
            return rc;
        }
    }
    const uint64_t kcqTarget = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
    if (kcqTarget > kcq_seq_read()) {
        uint64_t retired = 0ull;
        const IOReturn rc = waitWhileBusy
            ? ring_drain(true, kcqTarget, busyDeadlineNs, /*suspending=*/true)
            : kcq_wait(kcqTarget, drainNs, &retired);
        if (rc != kIOReturnSuccess) {
            (void)gPmBarrier.abort_drain();
            n1c_pm_wake_waiters();
            return rc;
        }
    }
    if (ctx.vcn.lock != nullptr) {
        const kern_return_t vkr = vcn5::quiesce(ctx);
        if (vkr != kIOReturnSuccess) {
            (void)gPmBarrier.abort_drain();
            n1c_pm_wake_waiters();
            return vkr;
        }
    }
    return kIOReturnSuccess;
}

// Closes the barrier for a suspend that gives up running work. Submitters must still have left the
// driver; jobs already on the rings are not waited for because power-off ends them.
IOReturn n1c_pm_force_suspend(BringupContext &ctx, uint32_t drainTimeoutMs) {
    if (!gPmBarrier.begin_drain()) return kIOReturnBusy;
    const uint64_t deadlineNs = n1c_now_ns() + static_cast<uint64_t>(drainTimeoutMs) * 1000000ull;
    while (gPmBarrier.in_flight() != 0u) {
        if (n1c_now_ns() >= deadlineNs) return kIOReturnTimeout;
        IOSleep(1);
    }
    if (n1c_hung()) return kIOReturnAborted;
    if (ctx.vcn.lock != nullptr) (void)vcn5::quiesce(ctx, /*forceRecovering=*/true);
    return kIOReturnSuccess;
}

void n1c_pm_abort_suspend(BringupContext &ctx) {
    if (ctx.vcn.lock != nullptr) vcn5::resume(ctx);
    (void)gPmBarrier.abort_drain();
    n1c_pm_wake_waiters();
}

void n1c_pm_finish_suspend() {
    (void)gPmBarrier.finish_suspend();
}

void n1c_pm_resume_open() {
    (void)gPmBarrier.resume_open();
    n1c_pm_wake_waiters();
}

void n1c_pm_quarantine() {
    gPmBarrier.quarantine();
    n1c_pm_wake_waiters();
    if (gCtx && gCtx->dev) {
        gSdmaUserRings.quarantineOnHang(*gCtx->dev);
    }
    gTimelineMgr.quarantineOnHang();
    gMesUmq.quarantineOnHang();
}

// VRAM contents are gone: every open session must report a lost device. Does not take s->lock,
// which a submitter waiting for the dead GPU may hold.
void n1c_poison_all_sessions() {
    if (!n1c_ensure_locks()) return;
    ScopedLock tbl(gSessionTableLock);
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        Session *s = gSlot[i];
        if (s && __atomic_load_n(&s->id, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_store_n(&s->poisoned, true, __ATOMIC_RELEASE);
        }
    }
}

// Calls fn(sessionToken) for every poisoned session, outside gSessionTableLock.
template <class Fn>
static void for_each_poisoned_session(Fn fn) {
    if (!n1c_ensure_locks()) return;
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        uint64_t token = 0ull;
        {
            ScopedLock tbl(gSessionTableLock);
            Session *s = gSlot[i];
            const uint32_t id = s ? __atomic_load_n(&s->id, __ATOMIC_ACQUIRE) : 0u;
            if (id != 0u && __atomic_load_n(&s->poisoned, __ATOMIC_ACQUIRE)) {
                token = (static_cast<uint64_t>(s->slot) << 32) | static_cast<uint64_t>(id);
            }
        }
        if (token != 0ull) fn(token);
    }
}

// After the reset and before queues are mapped again: user queues of lost sessions would go on
// running against VRAM that no longer holds their data.
void n1c_release_lost_queues(BringupContext &ctx) {
    if (!ctx.dev) return;
    for_each_poisoned_session([&](uint64_t token) {
        (void)gMesUmq.releaseSession(*ctx.dev, ctx.gmc, ctx.mes, token);
    });
}

// Once the user SDMA rings accept calls again: drop those of lost sessions, and wake everyone who
// waits for a fence of a job that power-off ended.
void n1c_complete_lost_work() {
    if (!gCtx || !gCtx->dev) return;
    for_each_poisoned_session([&](uint64_t token) {
        (void)gSdmaUserRings.releaseSession(*gCtx->dev, gCtx->gmc, token);
    });
    gTimelineMgr.completeOnRingReset(/*ringKind=*/0u, __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE));
    gTimelineMgr.completeOnRingReset(/*ringKind=*/1u, __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE));
}

IOReturn n1c_s3_restore_contexts(BringupContext &ctx) {
    if (!ctx.dev || !ctx.gmc.gfxhub.inited) return kIOReturnNotReady;
    n1c_ensure_locks();

    // Re-zero SDMA pre-zeroed source, then re-seed CP/KCQ WB seqno slots and hang
    // trackers from pre-S3 emitted counters. reset_ring_pointers_for_resume() zeroes
    // cp.wb_cpu and kcq.wb_cpu; without re-seeding *seq_slot = g*Emitted, the very
    // first post-S3 submit sees retired(0) < emitted(N), emits WAIT_REG_MEM64(N)
    // (deadlocking packet 1), and immediately trips hang_detect.
    n1c_s3_rezero_sdma_src(ctx);
    const uint64_t nowNs = n1c_now_ns();
    const uint64_t gfxEm = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    const uint64_t kcqEm = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
    const auto seed = garnets3::s3_ring_resume_seed(gfxEm, kcqEm, ctx.cp.wptr, ctx.kcq.wptr);
    {
        ScopedLock rl(gRingLock);
        if (volatile uint64_t *slot = gfx_seq_slot()) {
            __atomic_store_n(slot, seed.gfxWbSeq, __ATOMIC_RELEASE);
            sysmem_wmb();
        }
        __atomic_store_n(&gGfxRetired, seed.gfxRetired, __ATOMIC_RELEASE);
        __atomic_store_n(&gWc, seed.gfxWptr, __ATOMIC_RELEASE);
        garnet_telem::ring_acct_reset(gGfxAcct, seed.gfxRetired, nowNs);
    }
    {
        ScopedLock kl(gKcqRingLock);
        if (volatile uint64_t *kslot = kcq_seq_slot()) {
            __atomic_store_n(kslot, seed.kcqWbSeq, __ATOMIC_RELEASE);
            sysmem_wmb();
        }
        __atomic_store_n(&gKcqRetired, seed.kcqRetired, __ATOMIC_RELEASE);
        kcq_s3_reset_state_locked();
        garnet_telem::ring_acct_reset(gKcqAcct, seed.kcqRetired, nowNs);
    }
    {
        ScopedLock hl(gHangLock);
        gHang.lastRetired    = seed.gfxRetired;
        gHang.tProgress      = nowNs;
        gHang.hung           = seed.gfxHung;
        gKcqHang.lastRetired = seed.kcqRetired;
        gKcqHang.tProgress   = nowNs;
        gKcqHang.hung        = seed.kcqHung;
    }
    gHdpInvTracker.reset();

    // Re-upload shared SQ trap handler VRAM page before re-arming VMIDs (gVramPoolLock never nested with gVmidLock).
    if (n1c_sq_trap_on()) {
        ScopedLock vp(gVramPoolLock);
        sq_trap_upload_vram_page_locked();
    }

    // Re-initialize VMID pool, re-program SQ trap TBA/TRAP_EN across VMIDs 1..15, and re-program WS VMID 8 if active.
    {
        ScopedGfxOffGuard gfxGuard(*ctx.dev);
        if (!gfxGuard.ok()) return gfxGuard.status();
        ScopedLock vl(gVmidLock);
        (void)gfx_program_sq_trap_vmids(*ctx.dev, n1c_sq_trap_on(), garnet_sq_trap::kSqTrapTbaVa);
        gVmidPool.unbindAll();
        if (gParkRootPa != 0ull) {
            for (uint32_t v = 8u; v <= 15u; ++v) {
                (void)ctx_prepare_vmid_locked(v, gParkRootPa);
            }
        }
    }

    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        Session *s = nullptr;
        {
            ScopedLock tbl(gSessionTableLock);
            s = gSlot[i];
        }
        if (!s || !s->lock) continue;
        IOLockLock(s->lock);
        if (s->open) {
            s->boundVmid = 0u;
            ++s->tlbSeq;
            rdna4native::g2::gfx_qos_reset(s->gfxQos);
            garnet_vcn_ib_ring_reset(&s->videoIbRing);
            // Re-bind live GTT user-fence slots into this session's GART fence window.
            if (s->fWindowMc != 0ull && s->boUsed && s->bo) {
                for (uint32_t f = 0u; f < RDNA4N_FENCE_SLOTS; ++f) {
                    const FenceSlot &fs = s->fSlots[f];
                    if (!fs.used || fs.handle == 0u || fs.handle >= RDNA4N_MAX_BOS || !s->boUsed[fs.handle]) continue;
                    const Bo &b = s->bo[fs.handle];
                    if (b.kind == kBoGtt && b.hpages && fs.pageIdx < b.pageCount) {
                        (void)gart_write_pte(s->fWindowMc + static_cast<uint64_t>(f) * kPage, b.hpages[fs.pageIdx]);
                    }
                }
            }
            const uint64_t sessTok = (static_cast<uint64_t>(s->slot) << 32) | static_cast<uint64_t>(s->id);
            if (s->ws && s->rootPa != 0ull) {
                uint32_t vmid = 0u;
                const IOReturn rc = vmid_bind_for_submit(s, &vmid);
                if (rc != kIOReturnSuccess) {
                    IOLockUnlock(s->lock);
                    return rc;
                }
                {
                    ScopedLock vl(gVmidLock);
                    uint32_t mask = s->sdmaDirectSlotMask;
                    while (mask != 0u) {
                        if ((mask & 1u) != 0u) gVmidPool.beginSubmit(vmid);
                        mask >>= 1u;
                    }
                    // Balance the 1 transient submit pin acquired by vmid_bind_for_submit().
                    gVmidPool.endSubmit(vmid);
                }
                if (s->sdmaDirectSlotMask != 0u) {
                    s->sdmaDirectVmid = vmid;
                    gSdmaUserRings.rebindSessionVmid(sessTok, vmid);
                }
            } else if (!s->ws && s->sdmaDirectSlotMask != 0u) {
                uint32_t vmid = 0u;
                const IOReturn brc = (s->rootPa != 0ull)
                                         ? vmid_bind_for_submit(s, &vmid)
                                         : kIOReturnNotReady;
                if (brc == kIOReturnSuccess) {
                    {
                        ScopedLock vl(gVmidLock);
                        uint32_t mask = s->sdmaDirectSlotMask;
                        while (mask != 0u) {
                            if ((mask & 1u) != 0u) gVmidPool.beginSubmit(vmid);
                            mask >>= 1u;
                        }
                        // Balance the 1 transient submit pin acquired by vmid_bind_for_submit().
                        gVmidPool.endSubmit(vmid);
                    }
                    s->sdmaDirectVmid = vmid;
                    gSdmaUserRings.rebindSessionVmid(sessTok, vmid);
                } else {
                    // Fail-closed: drop stale DIRECT_USER slots before s3ResumeReprogram
                    // rather than reprogramming an unpinned/stale pre-S3 VMID.
                    (void)gSdmaUserRings.releaseSession(*ctx.dev, ctx.gmc, sessTok);
                    s->sdmaDirectSlotMask = 0u;
                    s->sdmaDirectVmid = 0u;
                }
            }
        }
        IOLockUnlock(s->lock);
    }

    // Rebuild MMHUB/DCN VMID 15 page tables wiped by D3cold/BACO (fails closed to VMID 0 on error).
    (void)display_vm_s3_resume(ctx);
    return kIOReturnSuccess;
}

// ---- User-space SDMA transfer ring & timeline syncobj engines --------------
namespace {

IOReturn sdma_resolve_fence_locked(Session *s, uint32_t handle, uint32_t offset, uint64_t *outAddr) {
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

void vram_pool_lock_cb(void *) {
    if (gVramPoolLock) IOLockLock(gVramPoolLock);
}

void vram_pool_unlock_cb(void *) {
    if (gVramPoolLock) IOLockUnlock(gVramPoolLock);
}

void vram_pool_sync_cb(void *ctx) {
    telemetry_v2_sync_vram(static_cast<const BringupContext *>(ctx));
}

void timeline_flush_vmid0_cb(void *) {
    (void)flush_vmid0();
}

void sdma_flush_vmid0_cb(void *) {
    // SdmaUserRingManager holds an outer ScopedGfxOffGuard before taking lock_.
    (void)flush_vmid0_locked();
}

void timeline_async_deliver_cb(void *, const uint64_t asyncRef[8], kern_return_t status,
                               uint64_t signaledValue, uint32_t objId) {
    OSAsyncReference64 ref {};
    for (uint32_t i = 0u; i < kOSAsyncRef64Count; ++i) {
        ref[i] = static_cast<io_user_reference_t>(asyncRef[i]);
    }
    io_user_reference_t cbArgs[2] = {
        static_cast<io_user_reference_t>(signaledValue),
        static_cast<io_user_reference_t>(objId),
    };
    (void)IOAccelGarnetNativeClient::dispatchAsyncResult64(ref, status, cbArgs, 2u);
}

void timeline_async_release_cb(void *, const uint64_t asyncRef[8]) {
    OSAsyncReference64 ref {};
    for (uint32_t i = 0u; i < kOSAsyncRef64Count; ++i) {
        ref[i] = static_cast<io_user_reference_t>(asyncRef[i]);
    }
    (void)IOUserClient::releaseAsyncReference64(ref);
}

} // namespace

void n1c_session_seqno_publish_locked(Session *s) {
    if (!s || !s->seqnoPage) return;
    const uint32_t sessId = __atomic_load_n(&s->id, __ATOMIC_ACQUIRE);
    if (sessId == 0u) return;

    GarnetSessionSeqnoSnapshot snap {};
    snap.session_id              = sessId;
    snap.gpu_hung                = n1c_hung();
    snap.session_poisoned        = __atomic_load_n(&s->poisoned, __ATOMIC_ACQUIRE);
    snap.global_gfx_retired      = gfx_seq_read();
    snap.session_gfx_emitted     = s->lastGfxSeq;
    snap.global_compute_retired  = kcq_seq_read();
    snap.session_compute_emitted = s->lastKcqSeq;
    snap.global_sdma_retired     = gSdmaUserRings.globalRetiredSeq();
    snap.session_sdma_emitted    = s->lastSdmaSeq;
    snap.global_vcn_retired      = gCtx ? gCtx->vcn.userRetired : 0ull;
    snap.session_vcn_emitted     = seq_raw(s->lastVcnSeq);
    const uint64_t sessTok       = (static_cast<uint64_t>(s->slot) << 32) | static_cast<uint64_t>(sessId);
    gSdmaUserRings.snapshotSessionSlotsNoLock(
        sessTok, &snap.owned_sdma_slot_mask, snap.sdma_slot_rptr, snap.sdma_slot_fence);
    snap.now_ns                  = n1c_now_ns();
    snap.publish_shadow_state    = false;
    snap.shadow_state            = 0ull;
    // Invalidate HDP 7.0 read cache strictly BEFORE exposing newly retired seqnos in RO seqnoPage.
    n1c_hdp_invalidate_all(snap.global_gfx_retired, snap.global_compute_retired,
                           snap.global_sdma_retired, snap.global_vcn_retired);
    garnet_seqno_page_publish(s->seqnoPage, &snap);
}

void n1c_session_seqno_publish_all_irq_locked() {
    const uint64_t gfxRet  = gfx_seq_read();
    const uint64_t cmpRet  = kcq_seq_read();
    const uint64_t sdmaRet = gSdmaUserRings.globalRetiredSeq();
    const uint64_t vcnRet  = gCtx ? gCtx->vcn.userRetired : 0ull;
    const bool hung        = n1c_hung();
    const uint64_t nowNs   = n1c_now_ns();

    n1c_hdp_invalidate_all(gfxRet, cmpRet, sdmaRet, vcnRet);

    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        rdna4n_session_seqno_page *page = gSeqnoPages[i];
        Session *s = __atomic_load_n(&gSlot[i], __ATOMIC_ACQUIRE);
        if (!page || !s) continue;
        const uint32_t sessId = __atomic_load_n(&s->id, __ATOMIC_ACQUIRE);
        if (sessId == 0u || page->session_id != sessId) continue;

        GarnetSessionSeqnoSnapshot snap {};
        snap.session_id              = sessId;
        snap.gpu_hung                = hung;
        snap.session_poisoned        = __atomic_load_n(&s->poisoned, __ATOMIC_ACQUIRE);
        snap.global_gfx_retired      = gfxRet;
        snap.session_gfx_emitted     = __atomic_load_n(&s->lastGfxSeq, __ATOMIC_RELAXED);
        snap.global_compute_retired  = cmpRet;
        snap.session_compute_emitted = __atomic_load_n(&s->lastKcqSeq, __ATOMIC_RELAXED);
        snap.global_sdma_retired     = sdmaRet;
        snap.session_sdma_emitted    = __atomic_load_n(&s->lastSdmaSeq, __ATOMIC_RELAXED);
        snap.global_vcn_retired      = vcnRet;
        snap.session_vcn_emitted     = seq_raw(__atomic_load_n(&s->lastVcnSeq, __ATOMIC_RELAXED));
        const uint64_t sessTok       = (static_cast<uint64_t>(i) << 32) | static_cast<uint64_t>(sessId);
        gSdmaUserRings.snapshotSessionSlotsNoLock(
            sessTok, &snap.owned_sdma_slot_mask, snap.sdma_slot_rptr, snap.sdma_slot_fence);
        snap.now_ns                  = nowNs;
        snap.publish_shadow_state    = false;
        snap.shadow_state            = 0ull;
        garnet_seqno_page_publish(page, &snap);
    }
}

void n1c_timeline_init(BringupContext &ctx) {
    if (!ctx.dev || !ctx.gmc.inited) return;
    if (!n1c_ensure_locks()) return;
    gTimelineMgr.setAsyncHooks(&timeline_async_deliver_cb, &timeline_async_release_cb, nullptr);
    (void)gTimelineMgr.init(*ctx.dev, ctx.gmc,
                            &n1c_dispatch_timeline_hw_job, nullptr,
                            &timeline_flush_vmid0_cb, nullptr);
    // Default-enable MES 12.1 UMQ unless explicitly disabled via `garnet-mes-umq=0`.
    uint32_t umqArg = 1u;
    const bool umqPresent = PE_parse_boot_argn("garnet-mes-umq", &umqArg, sizeof(umqArg));
    if (garnetboot::on_unless_zero(umqPresent, umqArg)) {
        {
            ScopedLock vl(gVmidLock);
            ensure_umq_gart_window_locked(ctx);
        }
        mes_umq::MesUmqVramHooks umqVram {};
        umqVram.lock   = &vram_pool_lock_cb;
        umqVram.unlock = &vram_pool_unlock_cb;
        umqVram.ctx    = &ctx;
        gMesUmq.setVramHooks(umqVram);

        mes_umq::MesUmqGartHooks umqGart {};
        umqGart.mapPage   = &umq_gart_map_page_cb;
        umqGart.unmapPage = &umq_gart_unmap_page_cb;
        umqGart.ctx       = &ctx;
        umqGart.baseMc    = gUmqGartBaseMc;
        gMesUmq.setGartHooks(umqGart);
        gMesUmq.setSqTrapConfig(n1c_sq_trap_on(), garnet_sq_trap::kSqTrapTbaVa);
        (void)gMesUmq.init(*ctx.dev, ctx.mes);
    }
}

void n1c_timeline_shutdown(BringupContext &ctx) {
    if (!ctx.dev) return;
    gMesUmq.shutdown(*ctx.dev, ctx.gmc, ctx.mes);
    gUmqGartBaseMc = 0ull;
    gTimelineMgr.shutdown(*ctx.dev, ctx.gmc);
}

void n1c_timeline_s3_quiesce() {
    if (gCtx && gCtx->dev) {
        gMesUmq.s3Quiesce(*gCtx->dev, gCtx->mes);
    }
    gTimelineMgr.s3Quiesce();
}

void n1c_timeline_s3_resume() {
    if (gCtx && gCtx->dev) {
        if (gMesUmq.activeCount() > 0u) {
            (void)flush_mes_vmids();
        }
        gMesUmq.s3Resume(*gCtx->dev, gCtx->gmc, gCtx->mes);
    }
    gTimelineMgr.s3Resume();
}

IOReturn n1c_s3_verify_kgq_after_umq() {
    const bool cpInited = (gCtx && gCtx->dev && gCtx->cp.inited);
    const bool alreadyHung = n1c_hung();
    const auto preAction = garnet_s3::decide_post_umq_kgq_verify_action(cpInited, alreadyHung, 0u);
    if (preAction == garnet_s3::PostUmqKgqVerifyAction::SkipNotInited) {
        return kIOReturnSuccess;
    }
    if (preAction == garnet_s3::PostUmqKgqVerifyAction::QuarantineHung) {
        AMDGPU_LOG("s3", "post-umq KGQ EOP sanity probe aborted: GPU already hung");
        return kIOReturnNotResponding;
    }
    uint32_t eopFence = 0u;
    kern_return_t eopKr = kIOReturnSuccess;
    uint64_t cpWptr = 0ull;
    uint32_t cpRptr = 0u;
    {
        ScopedLock rl(gRingLock);
        eopKr = cp_submit_eop_test(*gCtx->dev, gCtx->cp, 500000u, &eopFence);
        __atomic_store_n(&gWc, gCtx->cp.wptr, __ATOMIC_RELEASE);
        cpWptr = gCtx->cp.wptr;
        if (gCtx->cp.rptr_cpu) {
            sysmem_rmb();
            cpRptr = *gCtx->cp.rptr_cpu;
        }
    }
    const uint32_t gfxoffHwAllowed =
        __atomic_load_n(&gCtx->dev->gfxoffHwAllowed, __ATOMIC_ACQUIRE) ? 1u : 0u;
    const auto action = garnet_s3::decide_post_umq_kgq_verify_action(true, false, static_cast<uint32_t>(eopKr));
    if (action != garnet_s3::PostUmqKgqVerifyAction::Ok) {
        AMDGPU_LOG("s3", "post-umq KGQ EOP sanity probe FAILED (%#x) cpWptr=0x%llx cpRptr=0x%x gfxoffHwAllowed=%u umqActive=%u",
                   eopKr, (unsigned long long)cpWptr, cpRptr, gfxoffHwAllowed, gMesUmq.activeCount());
        return eopKr;
    }
    AMDGPU_LOG("s3", "post-umq KGQ EOP sanity probe ok fence=%u cpWptr=0x%llx cpRptr=0x%x umqActive=%u",
               eopFence, (unsigned long long)cpWptr, cpRptr, gMesUmq.activeCount());
    return kIOReturnSuccess;
}

void n1c_timeline_drain_for_close(const N1cRef &ref) {
    if (ref.id == 0u) return;
    gTimelineMgr.drainSession(make_session_token(ref));
}

void n1c_sdma_user_init(BringupContext &ctx) {
    if (!ctx.dev || !ctx.sdma.instance[0].enabled) return;
    if (!n1c_ensure_locks()) return;
    sdma_user::SdmaVramLockHooks vramHooks {};
    vramHooks.lock        = &vram_pool_lock_cb;
    vramHooks.unlock      = &vram_pool_unlock_cb;
    vramHooks.on_change   = &vram_pool_sync_cb;
    vramHooks.flush_vmid0 = &sdma_flush_vmid0_cb;
    vramHooks.ctx         = &ctx;
    gSdmaUserRings.setVramLockHooks(vramHooks);
    (void)gSdmaUserRings.init(*ctx.dev, ctx.sdma);
}

void n1c_sdma_user_shutdown(BringupContext &ctx) {
    if (!ctx.dev) return;
    gSdmaUserRings.shutdown(*ctx.dev, ctx.gmc);
}

IOReturn n1c_sdma_user_s3_quiesce(BringupContext &ctx, uint64_t timeoutUs) {
    if (!ctx.dev) return kIOReturnSuccess;
    (void)mes_kern_gfx_s3_quiesce(ctx);
    return gSdmaUserRings.s3QuiesceAndDrain(*ctx.dev, timeoutUs);
}

IOReturn n1c_sdma_user_s3_resume(BringupContext &ctx) {
    if (!ctx.dev) return kIOReturnSuccess;
    mes_kern_gfx_s3_resume(ctx);
    return gSdmaUserRings.s3ResumeReprogram(*ctx.dev);
}

IOReturn n1c_sdma_query(const N1cRef &ref, rdna4n_sdma_query_out *out) {
    if (!out) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    IOLockUnlock(s->lock);

    if (!gCtx || !gCtx->dev) return kIOReturnNotReady;
    static_assert(sizeof(rdna4n_sdma_query_out) == sizeof(garnet_sdma_query_out), "sdma query size");
    garnet_sdma_query_out tmp {};
    const kern_return_t kr = gSdmaUserRings.queryCaps(*gCtx->dev, &tmp);
    if (kr == kIOReturnSuccess) {
        memcpy(out, &tmp, sizeof(*out));
    }
    return kr;
}

IOReturn n1c_sdma_ring_alloc(const N1cRef &ref, const rdna4n_sdma_ring_alloc_in *in,
                             rdna4n_sdma_ring_alloc_out *out) {
    if (!in || !out) return kIOReturnBadArgument;
    if ((in->flags & GARNET_SDMA_RING_F_DIRECT_USER) != 0u) {
        // BAR2 doorbell mmap is permanently refused (BAR2 Page 0 hosts all kernel doorbells).
        return kIOReturnNotPermitted;
    }
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        return gateRc;
    }
    if (!gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return kIOReturnNotReady;
    }

    uint32_t vmid = 0u;
    const IOReturn brc = vmid_bind_for_submit(s, &vmid);
    if (brc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        return brc;
    }

    static_assert(sizeof(rdna4n_sdma_ring_alloc_in) == sizeof(garnet_sdma_ring_alloc_in), "sdma alloc in size");
    static_assert(sizeof(rdna4n_sdma_ring_alloc_out) == sizeof(garnet_sdma_ring_alloc_out), "sdma alloc out size");
    garnet_sdma_ring_alloc_in gin {};
    garnet_sdma_ring_alloc_out gout {};
    memcpy(&gin, in, sizeof(gin));
    const uint64_t tok = make_session_token(ref);
    const kern_return_t kr = gSdmaUserRings.allocUserRing(*gCtx->dev, gCtx->gmc, tok, vmid, gin, &gout);
    vmid_end_submit(s, vmid);
    if (kr == kIOReturnSuccess) {
        memcpy(out, &gout, sizeof(*out));
        n1c_session_seqno_publish_locked(s);
    }
    IOLockUnlock(s->lock);
    return kr;
}

IOReturn n1c_sdma_ring_free(const N1cRef &ref, uint32_t slotIndex) {
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (!gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return kIOReturnNotReady;
    }
    if (slotIndex < GARNET_SDMA_MAX_SLOTS && s->sdmaSlotSeq[slotIndex] != 0ull) {
        // Stopping a queue in the middle of a copy loses the slot for good, so wait first and
        // leave the ring as it is if the job needs longer.
        uint64_t own[GARNET_SDMA_MAX_SLOTS] {};
        own[slotIndex] = s->sdmaSlotSeq[slotIndex];
        bool busy = false;
        const kern_return_t wrc = gSdmaUserRings.waitSlotSeqs(*gCtx->dev, own, kWaitCapNs / 1000ull, &busy);
        if (wrc == kIOReturnSuccess && busy) {
            IOLockUnlock(s->lock);
            return kIOReturnBusy;
        }
        s->sdmaSlotSeq[slotIndex] = own[slotIndex];
    }
    const uint64_t tok = make_session_token(ref);
    const bool wasDirect = (slotIndex < 32u) && ((s->sdmaDirectSlotMask & (1u << slotIndex)) != 0u);
    const kern_return_t kr = gSdmaUserRings.freeUserRing(*gCtx->dev, gCtx->gmc, tok, slotIndex);
    if (wasDirect) {
        s->sdmaDirectSlotMask &= ~(1u << slotIndex);
        const uint32_t pinVmid = s->sdmaDirectVmid;
        if (s->sdmaDirectSlotMask == 0u) s->sdmaDirectVmid = 0u;
        if (!s->ws && pinVmid != 0u) {
            ScopedLock vl(gVmidLock);
            gVmidPool.endSubmit(pinVmid);
            if (kr != kIOReturnSuccess) {
                (void)gVmidPool.quarantine(reinterpret_cast<uintptr_t>(s), pinVmid);
            }
        }
    }
    IOLockUnlock(s->lock);
    return kr;
}

IOReturn n1c_sdma_submit(const N1cRef &ref, const void *inBuf, uint32_t inBytes,
                         rdna4n_sdma_submit_out *out) {
    if (!inBuf || !out || inBytes < sizeof(rdna4n_sdma_submit_in) || inBytes > 4096u) {
        return kIOReturnBadArgument;
    }
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    static_assert(sizeof(rdna4n_sdma_submit_in) == sizeof(garnet_sdma_submit_in), "sdma submit in size");
    static_assert(sizeof(rdna4n_sdma_submit_out) == sizeof(garnet_sdma_submit_out), "sdma submit out size");
    garnet_sdma_submit_in req {};
    memcpy(&req, inBuf, sizeof(req));
    if (req.num_ibs == 0u || req.num_ibs > GARNET_SDMA_MAX_IBS_PER_SUBMIT) {
        return kIOReturnBadArgument;
    }
    const uint32_t expectBytes = static_cast<uint32_t>(
        sizeof(garnet_sdma_submit_in) + static_cast<size_t>(req.num_ibs) * sizeof(rdna4n_cs_ib));
    if (inBytes != expectBytes) return kIOReturnBadArgument;

    const size_t ibsBytes = static_cast<size_t>(req.num_ibs) * sizeof(rdna4n_cs_ib);
    struct IbsBuf {
        rdna4n_cs_ib *p;
        size_t bytes;
        ~IbsBuf() { if (p) IOFree(p, bytes); }
    } ibsBuf { static_cast<rdna4n_cs_ib *>(IOMalloc(ibsBytes)), ibsBytes };
    if (!ibsBuf.p) return kIOReturnNoMemory;
    rdna4n_cs_ib *ibs = ibsBuf.p;
    memcpy(ibs, static_cast<const uint8_t *>(inBuf) + sizeof(garnet_sdma_submit_in), ibsBytes);

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        return gateRc;
    }
    if (!gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return kIOReturnNotReady;
    }
    if (!id_live(s->ctxUsed, RDNA4N_MAX_CTX, req.ctx_id)) {
        IOLockUnlock(s->lock);
        return kIOReturnNotFound;
    }
    for (uint32_t i = 0u; i < req.num_ibs; ++i) {
        const uint64_t stripped = va_strip(ibs[i].va_start);
        if (!session_exec_covered_mru(s, stripped, ibs[i].ib_bytes)) {
            IOLockUnlock(s->lock);
            return kIOReturnNotPermitted;
        }
    }
    uint32_t vmid = 0u;
    const IOReturn brc = vmid_bind_for_submit(s, &vmid);
    if (brc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        return brc;
    }
    uint64_t userFenceAddr = 0ull;
    if ((req.flags & GARNET_SDMA_SUBMIT_F_HAS_FENCE) != 0u) {
        const IOReturn frc = sdma_resolve_fence_locked(s, req.fence_handle, req.fence_offset, &userFenceAddr);
        if (frc != kIOReturnSuccess) {
            vmid_end_submit(s, vmid);
            IOLockUnlock(s->lock);
            return frc;
        }
    }
    const uint64_t tok = make_session_token(ref);

    // vmid_bind_for_submit() already pinned vmid under gVmidLock against concurrent steal;
    // hand off lifetime tracking to gVmidPool[kDomainSdma0 + slot] under gVmidLock before releasing the pin.
    smu_idle_dpm_note_activity(/*canBlock=*/false,
                               rdna4pwr::idle_dpm_submit_heavy(RDNA4N_HW_IP_SDMA, s->ws));

    sdma_user::CrossQueueFenceMap fenceMap {};
    fenceMap.fence_gpu_addr[GARNET_RING_KIND_GFX]     = gCtx->cp.wb_cpu ? (gCtx->cp.wb_bus + kWbOffsetNativeSeq) : 0ull;
    fenceMap.fence_gpu_addr[GARNET_RING_KIND_COMPUTE] = gCtx->kcq.wb_cpu ? (gCtx->kcq.wb_bus + kWbOffsetComputeSeq) : 0ull;
    fenceMap.fence_gpu_addr[GARNET_RING_KIND_VCN]     = 0ull;
    fenceMap.fence_gpu_addr[GARNET_RING_KIND_SDMA]    = 0ull;
    fenceMap.emitted_by_ring[GARNET_RING_KIND_GFX]     = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
    fenceMap.retired_by_ring[GARNET_RING_KIND_GFX]     = gfx_seq_read();
    fenceMap.emitted_by_ring[GARNET_RING_KIND_COMPUTE] = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
    fenceMap.retired_by_ring[GARNET_RING_KIND_COMPUTE] = kcq_seq_read();
    fenceMap.emitted_by_ring[GARNET_RING_KIND_VCN]     = gCtx->vcn.userEmitted;
    fenceMap.retired_by_ring[GARNET_RING_KIND_VCN]     = gCtx->vcn.userRetired;
    fenceMap.user_fence_gpu_va                         = userFenceAddr;

    garnet_sdma_submit_out gout {};
    const kern_return_t kr = gSdmaUserRings.submitAsyncIb(
        *gCtx->dev, gCtx->gmc, tok, vmid, req, ibs, fenceMap, &gout);
    if (kr == kIOReturnSuccess) {
        const uint64_t rawSeq = garnet_seq_raw(gout.seqno);
        if (!s->ws) {
            ScopedLock vl(gVmidLock);
            if (gVmidPool.ownerOf(vmid) == reinterpret_cast<uintptr_t>(s)) {
                gVmidPool.noteSubmit(vmid, rdna4vmid::kDomainSdma0 + gout.slot_index, rawSeq);
            }
            gVmidPool.endSubmit(vmid);
        }
        s->sdmaSlotSeq[gout.slot_index] = rawSeq;
        if (rawSeq > s->lastSdmaSeq) {
            s->lastSdmaSeq = rawSeq;
            s->lastSdmaSubmitNs = n1c_now_ns();
        }
        if (userFenceAddr != 0ull && rawSeq > s->bo[req.fence_handle].sdmaFenceSeq) {
            s->bo[req.fence_handle].sdmaFenceSeq = rawSeq;
        }
        n1c_session_seqno_publish_locked(s);
        trace_ring_emit(RDNA4N_TRACE_EV_SDMA_SUBMIT, 0u, s->id,
                        trace_ring::trace_pid_of(s->ownerPid), rawSeq, vmid, 0ull);
        memcpy(out, &gout, sizeof(*out));
    } else if (!s->ws) {
        ScopedLock vl(gVmidLock);
        gVmidPool.endSubmit(vmid);
    }
    IOLockUnlock(s->lock);
    return kr;
}

IOReturn n1c_sdma_wait(const N1cRef &ref, uint64_t targetSeq, uint64_t timeoutNs, uint64_t out[3]) {
    if (!out) return kIOReturnBadArgument;
    out[0] = out[1] = out[2] = 0ull;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const uint32_t sessSlot = ref.slot;
    const uint32_t sessId = s->id;
    const uint32_t sessPid = trace_ring::trace_pid_of(s->ownerPid);
    IOLockUnlock(s->lock);

    if (!gCtx || !gCtx->dev) return kIOReturnNotReady;
    const uint64_t cappedNs = wait_timeout_ns(timeoutNs);
    const uint64_t timeoutUs = (cappedNs + 999ull) / 1000ull;
    bool busy = false;
    uint64_t retired = 0ull, emitted = 0ull;
    const kern_return_t kr = gSdmaUserRings.waitSeq(
        *gCtx->dev, targetSeq, timeoutUs, &busy, &retired, &emitted);
    if (kr == kIOReturnSuccess) {
        const uint64_t retiredRaw = garnet_seq_raw(retired);
        n1c_hdp_invalidate_ring(kHdpRingSdma, retiredRaw);
        if (!busy) {
            const uint64_t targetRaw = garnet_seq_raw(targetSeq);
            if (targetRaw > retiredRaw && gCtx->dev->rmmio && !gCtx->dev->graphicsPowerQuarantined()) {
                // Out-of-order multi-slot SDMA completion ahead of an older in-flight slot:
                // invalidate HDP directly without advancing the contiguous SDMA watermark.
                amdgpu_hdp_invalidate(*gCtx->dev);
            }

            uint64_t deltaNs = 0ull;
            uint64_t newlyRetired = 0ull;
            bool shouldCredit = false;
            if (Session *s2 = session_acquire(ref)) {
                const uint64_t doneRaw = (targetRaw > retiredRaw) ? targetRaw : retiredRaw;
                newlyRetired = (doneRaw < s2->lastSdmaSeq) ? doneRaw : s2->lastSdmaSeq;
                if (newlyRetired > s2->lastSdmaAccountedSeq) {
                    s2->lastSdmaAccountedSeq = newlyRetired;
                    deltaNs = garnet_telem::vcn_elapsed_ns(s2->lastSdmaSubmitNs, n1c_now_ns());
                    shouldCredit = true;
                }
                IOLockUnlock(s2->lock);
            }
            if (shouldCredit) {
                if (deltaNs > 0ull) {
                    n1c_credit_session_gpu_time(sessSlot, sessId, deltaNs);
                }
                trace_ring_emit(RDNA4N_TRACE_EV_SDMA_RETIRE, 0u, sessId, sessPid, newlyRetired, deltaNs, 0ull);
            }
        }
    }
    out[0] = busy ? 1ull : 0ull;
    out[1] = retired;
    out[2] = emitted;
    return kr;
}

IOReturn n1c_timeline_create(const N1cRef &ref, uint32_t ownerUid,
                             const rdna4n_timeline_create_in *in,
                             rdna4n_timeline_create_out *out) {
    if (!in || !out) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const IOReturn gateRc = gpu_gate(s);
    const uint64_t tok = make_session_token(ref);
    IOLockUnlock(s->lock);
    if (gateRc != kIOReturnSuccess) return gateRc;
    return gTimelineMgr.create(tok, ownerUid, *in, out);
}

IOReturn n1c_timeline_destroy(const N1cRef &ref, uint32_t handle) {
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const uint64_t tok = make_session_token(ref);
    IOLockUnlock(s->lock);
    return gTimelineMgr.destroy(tok, handle);
}

IOReturn n1c_timeline_query(const N1cRef &ref, uint32_t handle, uint64_t out[2]) {
    if (!out) return kIOReturnBadArgument;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const uint64_t tok = make_session_token(ref);
    IOLockUnlock(s->lock);
    return gTimelineMgr.query(tok, handle, &out[0], &out[1]);
}

IOReturn n1c_timeline_signal(const N1cRef &ref, uint32_t handle, uint64_t value, uint64_t *outNewValue) {
    if (!outNewValue) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const IOReturn gateRc = gpu_gate(s);
    const uint64_t tok = make_session_token(ref);
    IOLockUnlock(s->lock);
    if (gateRc != kIOReturnSuccess) return gateRc;
    return gTimelineMgr.signalCpu(tok, handle, value, outNewValue);
}

IOReturn n1c_timeline_wait(const N1cRef &ref, const rdna4n_timeline_wait_in *in,
                           rdna4n_timeline_wait_out *out) {
    if (!in || !out) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const IOReturn gateRc = gpu_gate(s);
    const uint64_t tok = make_session_token(ref);
    IOLockUnlock(s->lock);
    if (gateRc != kIOReturnSuccess) return gateRc;
    return gTimelineMgr.waitSync(tok, *in, out);
}

IOReturn n1c_timeline_wait_async(const N1cRef &ref, uint32_t handle, uint64_t targetValue,
                                 uint64_t flags, uint64_t portKey, uint64_t callbackAddr,
                                 uint64_t refcon, const uint64_t asyncRef[8],
                                 bool *outAlreadySignaled) {
    if (!asyncRef || !outAlreadySignaled) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const IOReturn gateRc = gpu_gate(s);
    const uint64_t tok = make_session_token(ref);
    IOLockUnlock(s->lock);
    if (gateRc != kIOReturnSuccess) return gateRc;
    return gTimelineMgr.registerAsyncWait(
        tok, handle, targetValue, flags, portKey, callbackAddr, refcon, asyncRef, outAlreadySignaled);
}

IOReturn n1c_timeline_export(const N1cRef &ref, uint32_t handle, uint64_t *outToken) {
    if (!outToken) return kIOReturnBadArgument;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const uint64_t tok = make_session_token(ref);
    IOLockUnlock(s->lock);
    return gTimelineMgr.exportHandle(tok, handle, outToken);
}

IOReturn n1c_timeline_import(const N1cRef &ref, uint32_t callerUid, bool isAdmin,
                             uint64_t exportToken, uint64_t out[2]) {
    if (!out) return kIOReturnBadArgument;
    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const uint64_t tok = make_session_token(ref);
    IOLockUnlock(s->lock);
    uint32_t lh = 0u;
    uint64_t val = 0ull;
    const IOReturn rc = gTimelineMgr.importHandle(tok, callerUid, isAdmin, exportToken, &lh, &val);
    if (rc == kIOReturnSuccess) {
        out[0] = lh;
        out[1] = val;
    }
    return rc;
}

IOReturn n1c_submit_timeline(const N1cRef &ref, const void *inBuf, uint32_t inBytes,
                             rdna4n_cs_timeline_out *out) {
    if (!inBuf || !out) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const IOReturn gateRc = gpu_gate(s);
    const uint64_t tok = make_session_token(ref);
    const uint64_t nowNs = n1c_now_ns();
    if (gateRc == kIOReturnSuccess) {
        if (s->ws) {
            g5_note_ws_submit(nowNs);
        } else if (s->isApp && g5_on() && !g5_credit_check(s, nowNs)) {
            IOLockUnlock(s->lock);
            return kIOReturnBusy;
        }
    }
    IOLockUnlock(s->lock);
    if (gateRc != kIOReturnSuccess) return gateRc;
    // A queued SDMA job cannot fall back to compute like a direct one: refuse it here when no
    // slot can come free for it, instead of letting it wait until its deadline.
    if (garnet_timeline_submit_ip(inBuf, inBytes) == RDNA4N_HW_IP_SDMA && !gSdmaUserRings.hasSlotFor(tok)) {
        return kIOReturnNoResources;
    }
    return gTimelineMgr.submitTimeline(tok, inBuf, inBytes, out);
}

namespace {

bool umq_validate_and_collect_pin_locked(Session *s, uint64_t rawVa, uint64_t bytes,
                                         uint32_t reqFlags, GarnetUmqVaPinSet &pins) {
    if (!s || !s->maps || !s->vaOrder || rawVa == 0ull || bytes == 0ull) return false;
    const uint64_t stripped = va_strip(rawVa);
    const int idx = va_idx_find_covering(s->maps, s->vaOrder, s->vaCount, stripped);
    if (idx < 0) return false;
    const VaEnt &e = s->maps[idx];
    if (stripped < e.start || bytes > e.size || (stripped - e.start) > e.size - bytes) return false;
    // Require a real session-owned BO (reject PRT handle 0 and cross-session shadow handles).
    if (e.handle == 0u || e.handle >= RDNA4N_MAX_BOS || !s->boUsed[e.handle]) return false;
    if ((e.flags & reqFlags) != reqFlags) return false;
    if (pins.count >= GARNET_UMQ_MAX_PINNED_BOS) return false;
    pins.bo_handles[pins.count] = e.handle;
    pins.va_starts[pins.count]  = stripped;
    pins.va_sizes[pins.count]   = bytes;
    pins.count++;
    return true;
}

bool umq_resolve_control_page_locked(Session *s, uint64_t rawVa,
                                     uint64_t *outPhysPage, uint32_t *outPageOff,
                                     const uint8_t **outCpuPtr) {
    if (!s || !s->maps || !s->vaOrder || !s->boUsed || !s->bo ||
        !outPhysPage || !outPageOff || !outCpuPtr || rawVa == 0ull) {
        return false;
    }
    const uint64_t stripped = va_strip(rawVa);
    const int idx = va_idx_find_covering(s->maps, s->vaOrder, s->vaCount, stripped);
    if (idx < 0) return false;
    const VaEnt &e = s->maps[idx];
    if (stripped < e.start || 8ull > e.size || (stripped - e.start) > e.size - 8ull) return false;
    if (e.handle == 0u || e.handle >= RDNA4N_MAX_BOS || !s->boUsed[e.handle]) return false;
    const uint32_t rwFlags = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE;
    if ((e.flags & rwFlags) != rwFlags) return false;

    const Bo &b = s->bo[e.handle];
    // Require session-owned pinned GTT sysmem BO for VMID-0 GART wptr_addr
    // and zero-MMIO sysmem rptr/wptr ring-activity inspection.
    if (b.kind != kBoGtt || !b.gmd || !b.hpages) return false;
    const uint64_t delta = stripped - e.start;
    if (e.off > ~0ull - delta) return false;
    const uint64_t boOff = e.off + delta;
    if ((boOff & 7ull) != 0ull || boOff > b.size || (b.size - boOff) < 8ull) return false;
    const uint64_t pageIdx = boOff >> kPageShift;
    const uint32_t pageOff = static_cast<uint32_t>(boOff & (kPage - 1ull));
    if (pageIdx >= b.pageCount || pageOff > kPage - 8u) return false;
    const uint64_t physPage = b.hpages[pageIdx];
    if (physPage == 0ull || (physPage & (kPage - 1ull)) != 0ull) return false;
    void *cpuBase = b.gmd->getBytesNoCopy();
    if (!cpuBase || b.gmd->getLength() < boOff + 8ull) return false;

    *outPhysPage = physPage;
    *outPageOff  = pageOff;
    *outCpuPtr   = static_cast<const uint8_t *>(cpuBase) + boOff;
    return true;
}

} // namespace

IOReturn n1c_umq_create(const N1cRef &ref, const rdna4n_umq_create_in *in,
                        rdna4n_umq_create_out *out) {
    if (!in || !out) return kIOReturnBadArgument;
    if (garnet_umq_validate_create(in) != GARNET_UMQ_OK) {
        return (in->abi != GARNET_NATIVE_ABI_VERSION) ? kIOReturnUnsupported : kIOReturnBadArgument;
    }
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (s->ws) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }
    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess) {
        IOLockUnlock(s->lock);
        return gateRc;
    }

    uint32_t pinIdx = GARNET_UMQ_MAX_QUEUES_PER_SESSION;
    for (uint32_t q = 0u; q < GARNET_UMQ_MAX_QUEUES_PER_SESSION; ++q) {
        if (!s->umqPins[q].active) {
            pinIdx = q;
            break;
        }
    }
    if (pinIdx >= GARNET_UMQ_MAX_QUEUES_PER_SESSION) {
        IOLockUnlock(s->lock);
        return kIOReturnBusy;
    }

    // Validate ownership & permissions of ring, rptr, wptr, and EOP/CSA GPU VAs in this session's VM,
    // resolve GTT sysmem backing for wptr/rptr (VMID-0 GART + zero-MMIO busy check),
    // and pin the backing BOs against BO_FREE / VA_UNMAP before handing VAs to MES 12.1.
    GarnetUmqVaPinSet pins {};
    const uint32_t rxFlags  = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_EXECUTABLE;
    const uint32_t rwFlags  = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE;
    const uint32_t rwxFlags = rwFlags | RDNA4N_VM_PAGE_EXECUTABLE;
    const uint8_t *rptrCpuRaw = nullptr;
    const uint8_t *wptrCpuRaw = nullptr;
    mes_umq::UmqControlBacking ctrl {};
    bool vaOk = umq_validate_and_collect_pin_locked(s, in->ring_gpu_va, in->ring_size_bytes,
                                                    rxFlags, pins) &&
                umq_validate_and_collect_pin_locked(s, in->rptr_gpu_va, 8ull, rwFlags, pins) &&
                umq_validate_and_collect_pin_locked(s, in->wptr_gpu_va, 8ull, rwFlags, pins) &&
                umq_resolve_control_page_locked(s, in->rptr_gpu_va, &ctrl.rptrPhysPage,
                                                &ctrl.rptrPageOff, &rptrCpuRaw) &&
                umq_resolve_control_page_locked(s, in->wptr_gpu_va, &ctrl.wptrPhysPage,
                                                &ctrl.wptrPageOff, &wptrCpuRaw);
    if (vaOk && (in->queue_type == RDNA4N_UMQ_TYPE_COMPUTE || in->eop_gpu_va != 0ull)) {
        vaOk = umq_validate_and_collect_pin_locked(s, in->eop_gpu_va, GARNET_UMQ_PAGE_BYTES, rwxFlags, pins);
    }
    if (!vaOk) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }
    ctrl.rptrCpu = reinterpret_cast<const volatile uint32_t *>(rptrCpuRaw);
    ctrl.wptrCpu = reinterpret_cast<const volatile uint64_t *>(wptrCpuRaw);

    pins.active = true;
    for (uint32_t i = 0u; i < pins.count; ++i) {
        s->bo[pins.bo_handles[i]].umqPinCount++;
    }
    s->umqPins[pinIdx] = pins;

    const uint64_t tok    = make_session_token(ref);
    const uint64_t rootPa = s->rootPa;
    const uint32_t pasid  = garnet_umq_session_pasid(ref.slot, ref.id);
    IOLockUnlock(s->lock);

    if (!gCtx || !gCtx->dev) {
        if (Session *sr = session_acquire(ref)) {
            umq_unpin_slot_locked(sr, pinIdx);
            IOLockUnlock(sr->lock);
        }
        return kIOReturnNotReady;
    }
    // Flush HDP write-combining buffers and invalidate MES GFXHUB VMIDs (1..7)
    // before MES_ADD_QUEUE so page tables written prior to UMQ creation are visible.
    const IOReturn flushRc = flush_mes_vmids();
    if (flushRc != kIOReturnSuccess) {
        if (Session *sr = session_acquire(ref)) {
            umq_unpin_slot_locked(sr, pinIdx);
            IOLockUnlock(sr->lock);
        }
        return flushRc;
    }

    const IOReturn rc = gMesUmq.createQueue(*gCtx->dev, gCtx->gmc, gCtx->mes,
                                            ref.slot, tok, pasid, rootPa, *in, ctrl, out);
    bool lateFaulted = false;
    if (Session *sr = session_acquire(ref)) {
        lateFaulted = (rc == kIOReturnSuccess) &&
            (__atomic_load_n(&sr->faulted, __ATOMIC_ACQUIRE) ||
             __atomic_load_n(&sr->poisoned, __ATOMIC_ACQUIRE));
        if (rc == kIOReturnSuccess && !lateFaulted &&
            (gMesUmq.hasQueue(tok, out->queue_id) || gMesUmq.sessionHasLeakedQueue(tok))) {
            sr->umqPins[pinIdx].queue_id = out->queue_id;
        } else if (!lateFaulted && !gMesUmq.sessionHasLeakedQueue(tok)) {
            // After an unanswered request MES may still use these BOs, so they stay pinned until close.
            umq_unpin_slot_locked(sr, pinIdx);
        }
        IOLockUnlock(sr->lock);
    } else if (rc == kIOReturnSuccess) {
        (void)gMesUmq.destroyQueue(*gCtx->dev, gCtx->gmc, gCtx->mes, tok, out->queue_id);
        return kIOReturnNotOpen;
    }
    if (lateFaulted) {
        const IOReturn drc = gMesUmq.destroyQueue(*gCtx->dev, gCtx->gmc, gCtx->mes, tok, out->queue_id);
        if (drc == kIOReturnSuccess || drc == kIOReturnNotFound) {
            if (Session *sr = session_acquire(ref)) {
                if (drc == kIOReturnSuccess || !gMesUmq.sessionHasLeakedQueue(tok)) {
                    umq_unpin_slot_locked(sr, pinIdx);
                }
                IOLockUnlock(sr->lock);
            }
        }
        return kIOReturnAborted;
    }
    if (rc == kIOReturnSuccess && in->queue_type == RDNA4N_UMQ_TYPE_COMPUTE) {
        smu_idle_dpm_note_activity(/*canBlock=*/false, /*heavy=*/true);
        compute_power_note_kcq_submit(/*directCompute=*/true);
    }
    return rc;
}

IOReturn n1c_umq_destroy(const N1cRef &ref, uint32_t queueId) {
    if (queueId == 0u) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (s->ws) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }
    const uint64_t tok = make_session_token(ref);
    IOLockUnlock(s->lock);

    if (!gCtx || !gCtx->dev) return kIOReturnNotReady;
    const IOReturn rc = gMesUmq.destroyQueue(*gCtx->dev, gCtx->gmc, gCtx->mes, tok, queueId);
    if (rc == kIOReturnSuccess) {
        (void)flush_mes_vmids();
    }
    if (rc == kIOReturnSuccess || rc == kIOReturnNotFound) {
        if (Session *sr = session_acquire(ref)) {
            if (rc == kIOReturnSuccess || !gMesUmq.sessionHasLeakedQueue(tok)) {
                for (uint32_t q = 0u; q < GARNET_UMQ_MAX_QUEUES_PER_SESSION; ++q) {
                    if (sr->umqPins[q].active && sr->umqPins[q].queue_id == queueId) {
                        umq_unpin_slot_locked(sr, q);
                        break;
                    }
                }
            }
            IOLockUnlock(sr->lock);
        }
    }
    return rc;
}

IOReturn n1c_umq_snapshot(uint32_t startIndex, RDNA4UmqSnapshot *out) {
    if (!out) return kIOReturnBadArgument;
    gMesUmq.snapshotQueues(startIndex, out);
    if (out->entry_count == 0u || !gSessionTableLock) {
        return kIOReturnSuccess;
    }

    // Resolve owning PIDs under gSessionTableLock after MesUmqManager::lock_ is released.
    ScopedLock tbl(gSessionTableLock);
    for (uint32_t i = 0u; i < out->entry_count && i < RDNA4_UMQ_SNAPSHOT_MAX_ENTRIES; ++i) {
        RDNA4UmqQueueInfo &q = out->entries[i];
        if ((q.flags & RDNA4_UMQ_QFLAG_ACTIVE) == 0u) {
            q.pid = -1;
            continue;
        }
        const uint32_t slot = q.session_slot;
        if (slot < kMaxSessions) {
            const Session *s = (slot == 0u) ? &gSess : gSlot[slot];
            if (s && s->open) {
                const int32_t pid = __atomic_load_n(&s->ownerPid, __ATOMIC_ACQUIRE);
                q.pid = (pid > 0) ? pid : -1;
            }
        }
    }
    return kIOReturnSuccess;
}

} // namespace amdgpu
