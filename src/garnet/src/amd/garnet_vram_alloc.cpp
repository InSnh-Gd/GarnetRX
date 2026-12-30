// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_vram_alloc.cpp: BO creation/free (kBoVis, kBoHi, kBoGtt, kBoHost),
// host-memory import with PCI BAR + EFI DRAM-top exclusion, BAR0/GTT client
// memory descriptors, deferred VRAM free queue, S3 VRAM eviction/restore,
// exclusive kernel VRAM allocator helpers, and DCN scanout selector bridges.

#include "garnet_submit_internal.hpp"
#include "garnet_display_vm_pure.h"

namespace amdgpu {

namespace {

// Allocate non-contiguous GTT system pages via IOBufferMemoryDescriptor and
// map them persistently through GarnetDmaMapping (AppleVTD IOVA when active,
// or EFI RAM-top validated physical pages when inactive). Must run strictly
// outside Ranks 0..4 and interrupt/CommandGate contexts.
IOReturn gtt_alloc_pages(uint64_t size, IOBufferMemoryDescriptor **outMd,
                         GarnetDmaMapping *outDma) {
    if (!outMd || !outDma || size == 0ull || (size & (kPage - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }
    const uint64_t pages = size >> kPageShift;
    if (pages == 0ull || pages > 0xFFFFFFFFull) return kIOReturnBadArgument;

    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        kIODirectionInOut | kIOMemoryKernelUserShared | kIOMemoryMapperNone,
        static_cast<vm_size_t>(size), PAGE_SIZE);
    if (!md) return kIOReturnNoMemory;
    if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        md->release();
        return kIOReturnNoMemory;
    }

    void *va = md->getBytesNoCopy();
    if (va) bzero(va, static_cast<size_t>(size));

    const uint64_t dramTop = __atomic_load_n(&gHostDramTop, __ATOMIC_ACQUIRE);
    GarnetDmaMapping dma {};
    const kern_return_t mkr = dma.mapScatterGather(
        md, 0ull, size, garnet_dma::kGpuDmaAddressBits,
        /*checkPciBars=*/false, nullptr, 0u, dramTop);
    if (mkr != kIOReturnSuccess || !dma.valid() || dma.pageCount != static_cast<uint32_t>(pages)) {
        dma.release();
        md->complete(kIODirectionInOut);
        md->release();
        return (mkr != kIOReturnSuccess) ? mkr : kIOReturnNotAligned;
    }

    *outMd = md;
    *outDma = dma;
    return kIOReturnSuccess;
}

uint32_t gMappedLeakBos   = 0u;
uint64_t gMappedLeakBytes = 0ull;
uint32_t gFlushLeakBos    = 0u;
uint64_t gFlushLeakBytes  = 0ull;
volatile uint64_t gHostImportRefuseLogCount = 0ull;

void log_host_import_refused(IOReturn rc, uint64_t size, const char *reason) {
    const uint64_t n = __atomic_add_fetch(&gHostImportRefuseLogCount, 1ull, __ATOMIC_RELAXED);
    if (n <= 8ull || (n & (n - 1ull)) == 0ull) {
        RDNA4LOG("n1c: BoImportHost refused: rc=0x%x size=%llu reason=%s (count=%llu)",
                 static_cast<uint32_t>(rc),
                 static_cast<unsigned long long>(size),
                 reason ? reason : "unknown",
                 static_cast<unsigned long long>(n));
    }
}

volatile uint64_t gN1cBoFailLogCount = 0ull;

enum : uint32_t {
    kBoFailHiBudget  = 1u << 0,
    kBoFailHiPool    = 1u << 1,
    kBoFailVisBudget = 1u << 2,
    kBoFailVisPool   = 1u << 3,
};

struct BoFailStats {
    uint64_t visFree;
    uint64_t hiFree;
    uint64_t appVramHeld;
    uint64_t appVisHeld;
    uint64_t vramCap;
    uint64_t visCap;
    uint64_t sysHeld;
    uint64_t sysPending;
};

// Caller must hold gVramPoolLock (protects VRAM pools, app budget, and sysmem quota counters).
BoFailStats bo_fail_stats_locked() {
    BoFailStats st {};
    if (gCtx) {
        st.visFree = gCtx->gmc.vram_alloc.is_inited()
                         ? gCtx->gmc.vram_alloc.bytes_free() : 0ull;
        st.hiFree  = gCtx->gmc.vram_alloc_hi.is_inited()
                         ? gCtx->gmc.vram_alloc_hi.bytes_free() : 0ull;
    }
    st.appVramHeld = gAppVramHeld;
    st.appVisHeld  = gAppVisHeld;
    st.vramCap     = app_vram_cap_bytes();
    st.visCap      = app_vis_cap_bytes();
    st.sysHeld     = gSysHeldBytes;
    st.sysPending  = gSysPendingBytes;
    return st;
}

const char *bo_fail_reason(uint32_t bits) {
    const bool budget = (bits & (kBoFailHiBudget | kBoFailVisBudget)) != 0u;
    const bool pool   = (bits & (kBoFailHiPool | kBoFailVisPool)) != 0u;
    if (budget && pool) return "vram_budget_and_pool";
    if (budget) return "vram_budget";
    if (pool) return "vram_pool";
    return "vram_exhausted";
}

void log_bo_create_fail(const char *reason, const Place &p, uint64_t align,
                        uint64_t domains, uint64_t flags, bool isWs, bool isApp,
                        bool fullBar, const BoFailStats &st, uint32_t failBits) {
    const uint64_t seq = __atomic_add_fetch(&gN1cBoFailLogCount, 1ull, __ATOMIC_RELAXED);
    if (seq <= 8ull || (seq & (seq - 1ull)) == 0ull) {
        RDNA4LOG("n1c: BoCreate failed: seq=%llu reason=%s failBits=0x%x domains=0x%llx flags=0x%llx size=%llu align=%llu hiOk=%u isWs=%u isApp=%u fullBar=%u visFree=%llu hiFree=%llu appVramHeld=%llu appVisHeld=%llu vramCap=%llu visCap=%llu",
                 static_cast<unsigned long long>(seq), reason ? reason : "unknown",
                 static_cast<unsigned int>(failBits),
                 static_cast<unsigned long long>(domains),
                 static_cast<unsigned long long>(flags),
                 static_cast<unsigned long long>(p.size),
                 static_cast<unsigned long long>(align),
                 p.hiOk ? 1u : 0u, isWs ? 1u : 0u, isApp ? 1u : 0u, fullBar ? 1u : 0u,
                 static_cast<unsigned long long>(st.visFree),
                 static_cast<unsigned long long>(st.hiFree),
                 static_cast<unsigned long long>(st.appVramHeld),
                 static_cast<unsigned long long>(st.appVisHeld),
                 static_cast<unsigned long long>(st.vramCap),
                 static_cast<unsigned long long>(st.visCap));
    }
}

void log_gtt_create_fail(const char *reason, const Place &p, uint64_t align,
                         uint64_t domains, uint64_t flags, bool isWs, bool isApp,
                         bool fullBar, const BoFailStats &st,
                         uint64_t gttBytes, uint64_t gttCap, uint64_t gttMaxBo,
                         uint64_t sysCap) {
    const uint64_t seq = __atomic_add_fetch(&gN1cBoFailLogCount, 1ull, __ATOMIC_RELAXED);
    if (seq <= 8ull || (seq & (seq - 1ull)) == 0ull) {
        RDNA4LOG("n1c: BoCreate failed: seq=%llu reason=%s failBits=0x0 domains=0x%llx flags=0x%llx size=%llu align=%llu hiOk=%u isWs=%u isApp=%u fullBar=%u visFree=%llu hiFree=%llu appVramHeld=%llu appVisHeld=%llu vramCap=%llu visCap=%llu gttBytes=%llu gttCap=%llu gttMaxBo=%llu sysHeld=%llu sysPending=%llu sysCap=%llu",
                 static_cast<unsigned long long>(seq), reason ? reason : "unknown",
                 static_cast<unsigned long long>(domains),
                 static_cast<unsigned long long>(flags),
                 static_cast<unsigned long long>(p.size),
                 static_cast<unsigned long long>(align),
                 p.hiOk ? 1u : 0u, isWs ? 1u : 0u, isApp ? 1u : 0u, fullBar ? 1u : 0u,
                 static_cast<unsigned long long>(st.visFree),
                 static_cast<unsigned long long>(st.hiFree),
                 static_cast<unsigned long long>(st.appVramHeld),
                 static_cast<unsigned long long>(st.appVisHeld),
                 static_cast<unsigned long long>(st.vramCap),
                 static_cast<unsigned long long>(st.visCap),
                 static_cast<unsigned long long>(gttBytes),
                 static_cast<unsigned long long>(gttCap),
                 static_cast<unsigned long long>(gttMaxBo),
                 static_cast<unsigned long long>(st.sysHeld),
                 static_cast<unsigned long long>(st.sysPending),
                 static_cast<unsigned long long>(sysCap));
    }
}

} // namespace

void vram_reclaim_or_defer(const VRAMAllocation &a, bool hi, uint64_t gfxSeq, uint64_t kcqSeq,
                           bool needWaitForInv) {
    if (a.size == 0ull || !gCtx) return;
    const uint64_t drainDeadlineNs = n1c_busy_drain_deadline();
    for (uint32_t attempt = 0u; attempt <= rdna4native::g2::kDeferredReclaimMaxRetries; ++attempt) {
        uint64_t waitGfx = 0ull;
        uint64_t waitKcq = 0ull;
        {
            ScopedLock vp(gVramPoolLock);
            deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());
            if (!needWaitForInv && gfx_seq_read() >= gfxSeq && kcq_seq_read() >= kcqSeq) {
                vram_pool_free_locked(gCtx->gmc, hi, a);
                telemetry_v2_sync_vram(gCtx);
                return;
            }
            if (gDeferredFreeCount < kMaxDeferredFrees) {
                gDeferredFrees[gDeferredFreeCount++] = DeferredVramFree{ a, hi, gfxSeq, kcqSeq };
                return;
            }
            if (attempt == rdna4native::g2::kDeferredReclaimMaxRetries) {
                if (gfx_seq_read() >= gfxSeq && kcq_seq_read() >= kcqSeq) {
                    vram_pool_free_locked(gCtx->gmc, hi, a);
                    telemetry_v2_sync_vram(gCtx);
                    return;
                }
                break;
            }
            waitGfx = gDeferredFrees[0].retireGfxSeq;
            waitKcq = gDeferredFrees[0].retireKcqSeq;
        }

        // Queue full: wait outside gVramPoolLock for oldest entry to retire so concurrent
        // multi-session frees do not silently drop a VRAM range.
        if (waitGfx > gfx_seq_read()) (void)ring_drain(false, waitGfx, drainDeadlineNs);
        if (waitKcq > kcq_seq_read()) (void)ring_drain(true, waitKcq, drainDeadlineNs);
        if (n1c_hung()) break;
    }

    const uint32_t leakedBos = __atomic_add_fetch(&gFlushLeakBos, 1u, __ATOMIC_ACQ_REL);
    const uint64_t leakedBytes = __atomic_add_fetch(&gFlushLeakBytes, a.size, __ATOMIC_ACQ_REL);
    RDNA4LOG("n1c: deferred VRAM reclaim queue saturated (hi=%u, %llu KiB at mc 0x%llx, hung=%u); quarantining range (%u BOs, %llu KiB leaked)",
             hi ? 1u : 0u, (unsigned long long)(a.size >> 10), (unsigned long long)a.gpu_va,
             n1c_hung() ? 1u : 0u, leakedBos, (unsigned long long)(leakedBytes >> 10));
}

namespace {

bool sdma_ready_for_s3(const BringupContext &ctx) {
    if (!ctx.dev || !ctx.gmc.inited || ctx.gmc.gart_pt_bus == 0ull ||
        ctx.gmc.dummy_page_bus == 0ull || n1c_hung()) {
        return false;
    }
    const auto &sdma = ctx.sdma.instance[0];
    return sdma.inited && sdma.enabled && !sdma.dma_unconfirmed &&
           !sdma.unresolved_fence && sdma.wb_cpu != nullptr;
}

void s3_bar0_read_vram(const DeviceContext &dev, uint64_t vramOff, void *dstCpu, uint64_t len) {
    uint8_t *dstBytes = static_cast<uint8_t *>(dstCpu);
    uint64_t pos = 0ull;
    while (pos + 8ull <= len) {
        const uint64_t v = *reinterpret_cast<const volatile uint64_t *>(dev.bar0 + vramOff + pos);
        memcpy(dstBytes + pos, &v, 8u);
        pos += 8ull;
    }
    while (pos + 4ull <= len) {
        const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(dev.bar0 + vramOff + pos);
        memcpy(dstBytes + pos, &v, 4u);
        pos += 4ull;
    }
    while (pos < len) {
        dstBytes[pos] = *reinterpret_cast<const volatile uint8_t *>(dev.bar0 + vramOff + pos);
        ++pos;
    }
}

// Reserve one reusable 16 MiB GART staging window (4096 pages) for S3 VRAM
// SDMA7 eviction/restore so multi-page non-contiguous IOBufferMemoryDescriptors
// never fail getPhysicalSegment() and never leak GART bump space.
constexpr uint32_t kS3StageMaxPages = static_cast<uint32_t>(garnets3::kEvictChunkBytes >> kPageShift);

IOReturn ensure_s3_stage_gart_locked(BringupContext &ctx, uint64_t *outGartMc) {
    if (!outGartMc || !ctx.dev || !ctx.gmc.inited) return kIOReturnNotReady;
    ScopedLock vl(gVmidLock);
    if (gS3StageGartMc == 0ull) {
        const uint64_t stageBytes = static_cast<uint64_t>(kS3StageMaxPages) * kPage;
        if (ctx.gmc.gart_bump_offset < kPage) ctx.gmc.gart_bump_offset = kPage;
        if (stageBytes > ctx.gmc.gart_size ||
            ctx.gmc.gart_bump_offset > ctx.gmc.gart_size - stageBytes) {
            return kIOReturnNoSpace;
        }
        gS3StageGartMc = ctx.gmc.gart_start + ctx.gmc.gart_bump_offset;
        ctx.gmc.gart_bump_offset += stageBytes;
    }
    *outGartMc = gS3StageGartMc;
    return kIOReturnSuccess;
}

// Reserve a second reusable 16 MiB VMID 0 GART window for PTE.DCC=1 VRAM mapping
// during S3 eviction/restore of GFX12 Inline DCC BOs (NOPTE direct VRAM bypasses DCC).
IOReturn ensure_s3_dcc_vram_gart_locked(BringupContext &ctx, uint64_t *outGartMc) {
    if (!outGartMc || !ctx.dev || !ctx.gmc.inited) return kIOReturnNotReady;
    ScopedLock vl(gVmidLock);
    if (gS3DccVramGartMc == 0ull) {
        const uint64_t stageBytes = static_cast<uint64_t>(kS3StageMaxPages) * kPage;
        if (ctx.gmc.gart_bump_offset < kPage) ctx.gmc.gart_bump_offset = kPage;
        if (stageBytes > ctx.gmc.gart_size ||
            ctx.gmc.gart_bump_offset > ctx.gmc.gart_size - stageBytes) {
            return kIOReturnNoSpace;
        }
        const uint64_t firstPte = ctx.gmc.gart_bump_offset >> kPageShift;
        const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
        if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(kS3StageMaxPages) * 8ull)) {
            return kIOReturnNoSpace;
        }
        gS3DccVramGartMc = ctx.gmc.gart_start + ctx.gmc.gart_bump_offset;
        ctx.gmc.gart_bump_offset += stageBytes;
    }
    *outGartMc = gS3DccVramGartMc;
    return kIOReturnSuccess;
}

IOReturn s3_map_vram_to_dcc_gart(BringupContext &ctx, uint64_t vramMc,
                                 uint64_t bytes, uint64_t dccGartMc) {
    if (!ctx.dev || !ctx.gmc.inited || dccGartMc == 0ull ||
        bytes == 0ull || (bytes & (kPage - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }
    const uint32_t nPages = static_cast<uint32_t>(bytes >> kPageShift);
    if (nPages == 0u || nPages > kS3StageMaxPages) return kIOReturnBadArgument;
    if (!garnetdispvm::vram_range_ok(vramMc, bytes, ctx.gmc.vram_start, ctx.gmc.real_vram_size)) {
        return kIOReturnBadArgument;
    }
    const uint64_t firstPte = (dccGartMc - ctx.gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
    if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(nPages) * 8ull)) {
        return kIOReturnNoSpace;
    }
    constexpr uint64_t kVramDccRwPte =
        PTEFlags::VALID | PTEFlags::READABLE | PTEFlags::WRITEABLE |
        PTEFlags::IS_PTE | PTEFlags::DCC_GFX12;
    for (uint32_t i = 0u; i < nPages; ++i) {
        uint64_t walkerPa = 0ull;
        if (!garnetdispvm::vram_mc_to_walker_pa(
                vramMc + static_cast<uint64_t>(i) * kPage,
                ctx.gmc.vram_start, ctx.gmc.real_vram_size, ctx.gmc.vram_base_offset, &walkerPa)) {
            return kIOReturnBadArgument;
        }
        const uint64_t pte = (walkerPa & garnetdispvm::kPteAddrMask) | kVramDccRwPte;
        WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, pte);
    }
    IOReturn fl = kIOReturnSuccess;
    {
        ScopedGfxOffGuard gfxGuard(*ctx.dev);
        if (!gfxGuard.ok()) {
            fl = gfxGuard.status();
            const uint64_t dummyPte = (ctx.gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
            for (uint32_t i = 0u; i < nPages; ++i) {
                WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, dummyPte);
            }
            storeFence();
            (void)gmc_hdp_flush(*ctx.dev);
        } else {
            ScopedLock tlb(gTlbLock);
            storeFence();
            (void)gmc_hdp_flush(*ctx.dev);
            fl = gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
            if (fl != kIOReturnSuccess) {
                const uint64_t dummyPte = (ctx.gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
                for (uint32_t i = 0u; i < nPages; ++i) {
                    WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, dummyPte);
                }
                storeFence();
                (void)gmc_hdp_flush(*ctx.dev);
                (void)gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
            }
        }
    }
    return fl;
}

bool s3_unmap_stage(BringupContext &ctx, uint64_t stageMc, uint64_t bytes) {
    if (!ctx.dev || stageMc == 0ull || ctx.gmc.dummy_page_bus == 0ull || bytes == 0ull) {
        return false;
    }
    const uint32_t nPages = static_cast<uint32_t>((bytes + kPage - 1ull) >> kPageShift);
    if (nPages == 0u || nPages > kS3StageMaxPages) return false;
    const uint64_t firstPte = (stageMc - ctx.gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
    if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(nPages) * 8ull)) return false;
    const uint64_t dummyPte = (ctx.gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
    for (uint32_t i = 0u; i < nPages; ++i) {
        WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, dummyPte);
    }
    ScopedGfxOffGuard gfxGuard(*ctx.dev);
    if (!gfxGuard.ok()) return false;
    ScopedLock tlb(gTlbLock);
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
    return gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u) == kIOReturnSuccess;
}

// Map an S3 eviction/restore descriptor persistently through GarnetDmaMapping
// (AppleVTD IOVA when active) and program VMID 0 GART staging PTEs.
// Caller MUST invoke strictly outside Ranks 0..4 and release stageDma AFTER
// s3_unmap_stage() completes.
IOReturn s3_map_md_to_stage(BringupContext &ctx, IOBufferMemoryDescriptor *md,
                            uint64_t bytes, uint64_t stageMc, GarnetDmaMapping &stageDma) {
    if (!md || bytes == 0ull || (bytes & (kPage - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }
    const uint32_t nPages = static_cast<uint32_t>(bytes >> kPageShift);
    if (nPages == 0u || nPages > kS3StageMaxPages) return kIOReturnBadArgument;

    const uint64_t dramTop = __atomic_load_n(&gHostDramTop, __ATOMIC_ACQUIRE);
    const kern_return_t mkr = stageDma.mapScatterGather(
        md, 0ull, bytes, garnet_dma::kGpuDmaAddressBits,
        /*checkPciBars=*/false, nullptr, 0u, dramTop);
    if (mkr != kIOReturnSuccess || !stageDma.valid() || stageDma.pageCount != nPages) {
        stageDma.release();
        return (mkr != kIOReturnSuccess) ? mkr : kIOReturnNotAligned;
    }

    // Write per-page GART PTEs directly into the reusable staging window and flush VMID 0.
    const uint64_t firstPte = (stageMc - ctx.gmc.gart_start) >> kPageShift;
    const uint64_t pteByteOff = ctx.gmc.gart_pt_vram_offset + firstPte * 8ull;
    if (!bar0_range_ok(*ctx.dev, pteByteOff, static_cast<uint64_t>(nPages) * 8ull)) {
        stageDma.release();
        return kIOReturnNoSpace;
    }
    for (uint32_t i = 0u; i < nPages; ++i) {
        const uint64_t pte = (stageDma.pages[i] & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
        WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, pte);
    }
    IOReturn fl = kIOReturnSuccess;
    bool cleared = false;
    {
        ScopedGfxOffGuard gfxGuard(*ctx.dev);
        if (!gfxGuard.ok()) {
            fl = gfxGuard.status();
            const uint64_t dummyPte = (ctx.gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
            for (uint32_t i = 0u; i < nPages; ++i) {
                WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, dummyPte);
            }
            storeFence();
            (void)gmc_hdp_flush(*ctx.dev);
            cleared = false;
        } else {
            ScopedLock tlb(gTlbLock);
            storeFence();
            (void)gmc_hdp_flush(*ctx.dev);
            fl = gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u);
            if (fl != kIOReturnSuccess) {
                const uint64_t dummyPte = (ctx.gmc.dummy_page_bus & ~0xFFFULL) | PTEFlags::SYSMEM_RW;
                for (uint32_t i = 0u; i < nPages; ++i) {
                    WBAR0_64_WC(*ctx.dev, pteByteOff + static_cast<uint64_t>(i) * 8ull, dummyPte);
                }
                storeFence();
                (void)gmc_hdp_flush(*ctx.dev);
                cleared = (gmc_flush_gpu_tlb_awake(*ctx.dev, ctx.gmc, ctx.gmc.gfxhub, 0u, 0u) ==
                           kIOReturnSuccess);
            }
        }
    }
    if (fl != kIOReturnSuccess) {
        // Release/quarantine strictly outside gTlbLock (Rank 4) and ScopedGfxOffGuard.
        stageDma.release(!cleared);
        return fl;
    }
    return kIOReturnSuccess;
}

// Stream one <= 16 MiB S3 VRAM chunk between VRAM and host RAM in a single
// batched SDMA7 COPY_LINEAR kick (up to 4 x 4 MiB packets, one pre/post GCR_REQ,
// one fence) using the reusable VMID 0 GART staging window and persistent IOVA.
// For GFX12 Inline DCC chunks, maps VRAM through a PTE.DCC=1 VMID 0 GART window
// with READ_CM=2 (evict decompress) or WRITE_CM=2 (restore uncompressed DCC tags).
IOReturn s3_sdma_transfer_chunk(BringupContext &ctx, IOBufferMemoryDescriptor *md,
                                uint64_t vramMc, uint64_t chunkLen, uint64_t &stageMc,
                                uint64_t &dccVramGartMc, bool vramToSys,
                                bool dcc, uint8_t dccMaxBlock) {
    const auto plan = garnets3::plan_s3_sdma_batch(chunkLen);
    if (!plan.complete || plan.count == 0u) return kIOReturnBadArgument;

    uint32_t metaCfg = 0u;
    if (dcc && !build_sdma7_linear_dcc_meta_config(vramToSys, dccMaxBlock, &metaCfg)) {
        return kIOReturnBadArgument;
    }

    if (stageMc == 0ull) {
        const IOReturn grc = ensure_s3_stage_gart_locked(ctx, &stageMc);
        if (grc != kIOReturnSuccess) return grc;
    }
    if (dcc && dccVramGartMc == 0ull) {
        const IOReturn drc = ensure_s3_dcc_vram_gart_locked(ctx, &dccVramGartMc);
        if (drc != kIOReturnSuccess) return drc;
    }

    GarnetDmaMapping stageDma {};
    const IOReturn mrc = s3_map_md_to_stage(ctx, md, chunkLen, stageMc, stageDma);
    if (mrc != kIOReturnSuccess) return mrc;

    if (dcc) {
        const IOReturn vrc = s3_map_vram_to_dcc_gart(ctx, vramMc, chunkLen, dccVramGartMc);
        if (vrc != kIOReturnSuccess) {
            const bool unmapOk = s3_unmap_stage(ctx, stageMc, chunkLen);
            stageDma.release(!unmapOk || n1c_hung());
            return vrc;
        }
    }

    const uint64_t vramBase = dcc ? dccVramGartMc : vramMc;
    SDMALinearCopyOp ops[garnets3::kS3SdmaMaxBatchOps] {};
    for (uint32_t i = 0u; i < plan.count; ++i) {
        const uint64_t vMc = vramBase + plan.ops[i].offset;
        const uint64_t sMc = stageMc + plan.ops[i].offset;
        ops[i] = SDMALinearCopyOp{
            vramToSys ? vMc : sMc,
            vramToSys ? sMc : vMc,
            plan.ops[i].bytes,
            metaCfg,
        };
    }
    const IOReturn sc = n1c_sdma_copy_batch_locked(ctx, ops, plan.count, 2000000ull);

    // Unmap GART PTEs (both DCC VRAM window and SysMem staging) and flush VMID 0 TLB
    // BEFORE releasing the AppleVTD IOVA mapping. Quarantine fail-closed on failure.
    const bool dccUnmapOk = !dcc || s3_unmap_stage(ctx, dccVramGartMc, chunkLen);
    const bool stageUnmapOk = s3_unmap_stage(ctx, stageMc, chunkLen);
    const bool unmapOk = dccUnmapOk && stageUnmapOk;
    const bool leakDma = !unmapOk || n1c_hung() ||
                         ctx.sdma.instance[0].unresolved_fence ||
                         (sc == kIOReturnTimeout);
    stageDma.release(leakDma);
    if (sc != kIOReturnSuccess) return sc;
    return unmapOk ? kIOReturnSuccess : kIOReturnIOError;
}

} // namespace

void deferred_frees_drain_locked(uint64_t gfxRetired, uint64_t kcqRetired) {
    if (!gCtx || gDeferredFreeCount == 0u) return;
    uint32_t out = 0u;
    bool freedAny = false;
    for (uint32_t i = 0u; i < gDeferredFreeCount; ++i) {
        const auto &e = gDeferredFrees[i];
        if (gfxRetired >= e.retireGfxSeq && kcqRetired >= e.retireKcqSeq) {
            vram_pool_free_locked(gCtx->gmc, e.hi, e.a);
            freedAny = true;
        } else {
            gDeferredFrees[out++] = e;
        }
    }
    gDeferredFreeCount = out;
    if (freedAny) telemetry_v2_sync_vram(gCtx);
}

void bo_detach_sysmem(Bo &b, DetachedSysMem *out) {
    if (!out) return;
    out->gmd       = b.gmd;
    out->hmd       = b.hmd;
    out->dma       = b.dma;
    out->hpages    = b.hpages;
    out->pageCount = b.pageCount;
    out->bytes     = b.size;
    out->isHost    = (b.kind == kBoHost);
    b.gmd       = nullptr;
    b.hmd       = nullptr;
    b.dma       = GarnetDmaMapping {};
    b.hpages    = nullptr;
    b.pageCount = 0u;
}

void detached_sys_release(DetachedSysMem &d, uint32_t mode) {
    if (d.sharedVramBo != nullptr) {
        void *svbo = d.sharedVramBo;
        const bool svboLeak = d.sharedVramBoLeak || (mode == kRelLeak);
        d.sharedVramBo = nullptr;
        d.sharedVramBoLeak = false;
        ioaccel_res::release_shared_bo(svbo, svboLeak);
    }

    const bool leak = d.isHost ? !host_may_release(mode) : (mode == kRelLeak);
    if (leak) {
        // Under kRelLeak (GPU HUNG / failed TLB flush): quarantine persistent
        // IODMACommand + pages + descriptor until reboot to prevent DMAR UAF.
        d.dma.release(/*quarantine=*/true);
        d = DetachedSysMem {};
        return;
    }

    // Strict release order: complete/release persistent IODMACommand FIRST
    // (which also frees d.dma.pages / d.hpages), THEN complete/release MD.
    d.dma.release(/*quarantine=*/false);
    if (d.isHost) {
        if (d.hmd) {
            const IODirection dir =
                (d.hmd->getDirection() == kIODirectionOut) ? kIODirectionOut : kIODirectionInOut;
            d.hmd->complete(dir);
            d.hmd->release();
        }
    } else if (d.gmd) {
        d.gmd->complete(kIODirectionInOut);
        d.gmd->release();
    }
    if (d.bytes != 0ull) {
        telemetry_v2_sub_sys(d.bytes);
    }
    d = DetachedSysMem {};
}

void detached_sys_release_list(DetachedSysMem *list, uint32_t count, uint32_t cap) {
    if (!list) return;
    for (uint32_t i = 0u; i < count; ++i) {
        detached_sys_release(list[i], list[i].mode);
    }
    if (cap > 0u) {
        IOFree(list, static_cast<size_t>(cap) * sizeof(DetachedSysMem));
    }
}

void bo_release_locked(Session *s, uint32_t handle, uint32_t mode, DetachedSysMem *detachedOut) {
    if (!s || handle == 0u || handle >= RDNA4N_MAX_BOS || !s->boUsed[handle]) return;
    Bo &b = s->bo[handle];
    const uint32_t vmdRefs = b.vmd ? static_cast<uint32_t>(b.vmd->getRetainCount()) : 0u;
    const bool vramReturnOk = rdna4native::g4::close_vram_return_ok(
        apps_on(), b.kind == kBoVis, b.vmd != nullptr, vmdRefs);
    const bool mappedLeak = (b.kind == kBoVis && !vramReturnOk);
    const bool leak = (mode == kRelLeak) || (b.pinLeak != 0u) || n1c_hung() || mappedLeak;

    // Release our BAR0 sub-descriptor reference; if another task still holds a
    // mapping (vmdRefs > 1), mappedLeak quarantines the VRAM range until reboot.
    if (b.vmd) {
        b.vmd->release();
        b.vmd = nullptr;
    }
    b.userMapped = 0u;

    if (mappedLeak) {
        const uint32_t leakedBos = __atomic_add_fetch(&gMappedLeakBos, 1u, __ATOMIC_ACQ_REL);
        const uint64_t leakedBytes = __atomic_add_fetch(&gMappedLeakBytes, b.size, __ATOMIC_ACQ_REL);
        RDNA4LOG("n1c: close slot %u BO %u (visible VRAM %llu KiB at mc 0x%llx) still CPU-mapped (%u refs); quarantining range (%u BOs, %llu KiB leaked)",
                 s->slot, handle, (unsigned long long)(b.size >> 10),
                 (unsigned long long)b.mc, vmdRefs, leakedBos,
                 (unsigned long long)(leakedBytes >> 10));
    }

    if (b.budgeted && !mappedLeak) {
        ScopedLock vp(gVramPoolLock);
        app_budget_drop(s, b.size, b.visCounted != 0u);
        b.budgeted = 0u;
    }

    if (b.sharedVramBo != nullptr) {
        void *svbo = b.sharedVramBo;
        b.sharedVramBo = nullptr;
        if (detachedOut) {
            // Defer shared BO teardown (and any cached IOVA IODMACommand::complete())
            // strictly outside s->lock (Rank 1).
            detachedOut->sharedVramBo     = svbo;
            detachedOut->sharedVramBoLeak = leak;
            detachedOut->mode             = leak ? kRelLeak : mode;
        } else {
            // Extreme OOM fallback when caller could not allocate a deferred list:
            // quarantine cached IOVAs so IODMACommand::complete() never runs under Rank 1.
            ioaccel_res::release_shared_bo(svbo, /*leak=*/true);
        }
    } else if (b.kind == kBoVis || b.kind == kBoHi) {
        const bool isHi = (b.kind == kBoHi);
        if (isHi) {
            s->hiBytes = s->hiBytes >= b.size ? (s->hiBytes - b.size) : 0ull;
        } else {
            s->visBytes = s->visBytes >= b.size ? (s->visBytes - b.size) : 0ull;
        }
        if (!leak && gCtx && b.vram.size != 0ull) {
            const bool needGl2Inv = bo_needs_free_gl2_inv(!isHi, b.dcc != 0u);
            uint64_t invSeq = 0ull;
            bool invOk = true;
            if (needGl2Inv) {
                IOReturn irc = bo_gpu_gl2_inv_async(&invSeq);
                if (irc != kIOReturnSuccess && !n1c_hung()) {
                    const uint64_t curGfx = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
                    if (curGfx > gfx_seq_read()) {
                        (void)wait_gfx_seq(curGfx, kWaitCapNs, nullptr);
                    }
                    irc = bo_gpu_gl2_inv_async(&invSeq);
                }
                if (irc != kIOReturnSuccess) {
                    if (n1c_hung()) {
                        invOk = false;
                    } else if (!gCtx->cp.inited) {
                        invOk = true;
                    } else {
                        const uint64_t curGfx = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
                        const uint64_t curKcq = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
                        if (curGfx > gfx_seq_read()) (void)wait_gfx_seq(curGfx, kWaitCapNs, nullptr);
                        if (curKcq > kcq_seq_read()) (void)kcq_wait(curKcq, kWaitCapNs, nullptr);
                        // A wait can end while the GPU is still busy: reuse only idle memory.
                        invOk = !n1c_hung() && gfx_seq_read() >= curGfx && kcq_seq_read() >= curKcq;
                    }
                }
            }
            if (invOk) {
                uint64_t gfxE = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
                if (invSeq > gfxE) gfxE = invSeq;
                const uint64_t kcqE = __atomic_load_n(&gKcqEmitted, __ATOMIC_ACQUIRE);
                vram_reclaim_or_defer(b.vram, isHi, gfxE, kcqE, needGl2Inv && invSeq != 0ull);
            } else {
                const uint32_t leakedBos = __atomic_add_fetch(&gFlushLeakBos, 1u, __ATOMIC_ACQ_REL);
                const uint64_t leakedBytes = __atomic_add_fetch(&gFlushLeakBytes, b.vram.size, __ATOMIC_ACQ_REL);
                RDNA4LOG("n1c: BoRelease slot %u BO %u GL2 inv failed (%llu KiB at mc 0x%llx, hung=%u); quarantining (%u BOs, %llu KiB leaked)",
                         s->slot, handle, (unsigned long long)(b.vram.size >> 10),
                         (unsigned long long)b.mc, n1c_hung() ? 1u : 0u,
                         leakedBos, (unsigned long long)(leakedBytes >> 10));
            }
        }
    } else if (b.kind == kBoGtt || b.kind == kBoHost) {
        if (b.kind == kBoGtt) {
            if (!leak) gart_clear_fence_slots_for_bo(s, handle);
            s->gttBytes = s->gttBytes >= b.size ? (s->gttBytes - b.size) : 0ull;
        } else {
            s->hostBytes = import_after_free(s->hostBytes, b.size);
        }
        if (b.sysCounted && !leak) {
            ScopedLock vp(gVramPoolLock);
            gSysHeldBytes = gSysHeldBytes >= b.size ? (gSysHeldBytes - b.size) : 0ull;
            b.sysCounted = 0u;
        }
        DetachedSysMem tmp {};
        bo_detach_sysmem(b, detachedOut ? detachedOut : &tmp);
        if (detachedOut) {
            detachedOut->mode = leak ? kRelLeak : mode;
        } else {
            // Extreme OOM fallback when caller could not allocate a deferred list:
            // quarantine so IODMACommand::complete() / md->complete() never run under Rank 1.
            detached_sys_release(tmp, kRelLeak);
        }
    }

    session_free_bo_handle(s, handle);
}

void session_release_all_bos(Session *s, uint32_t mode,
                             DetachedSysMem **outDetachedList,
                             uint32_t *outDetachedCount,
                             uint32_t *outDetachedCap) {
    if (outDetachedList) *outDetachedList = nullptr;
    if (outDetachedCount) *outDetachedCount = 0u;
    if (outDetachedCap) *outDetachedCap = 0u;
    if (!s || !s->boUsed || !s->bo) return;

    auto needsDeferredRelease = [](const Bo &bo) -> bool {
        return bo.kind == kBoGtt || bo.kind == kBoHost || bo.sharedVramBo != nullptr;
    };

    DetachedSysMem *list = nullptr;
    uint32_t count = 0u;
    uint32_t cap = 0u;
    if (outDetachedList && outDetachedCount && outDetachedCap) {
        uint32_t deferredBos = 0u;
        for (uint32_t h = 1u; h < RDNA4N_MAX_BOS; ++h) {
            if (s->boUsed[h] && needsDeferredRelease(s->bo[h])) {
                ++deferredBos;
            }
        }
        if (deferredBos > 0u) {
            list = static_cast<DetachedSysMem *>(
                IOMalloc(static_cast<size_t>(deferredBos) * sizeof(DetachedSysMem)));
            if (list) {
                bzero(list, static_cast<size_t>(deferredBos) * sizeof(DetachedSysMem));
                cap = deferredBos;
            }
        }
    }

    for (uint32_t h = 1u; h < RDNA4N_MAX_BOS; ++h) {
        if (!s->boUsed[h]) continue;
        if (list && count < cap && needsDeferredRelease(s->bo[h])) {
            DetachedSysMem d {};
            bo_release_locked(s, h, mode, &d);
            list[count++] = d;
        } else {
            bo_release_locked(s, h, mode, nullptr);
        }
    }

    if (outDetachedList && outDetachedCount && outDetachedCap) {
        *outDetachedList = list;
        *outDetachedCount = count;
        *outDetachedCap = cap;
    }
}

// ---- BO Create / Free / Host Import / Map ----------------------------------
IOReturn n1c_bo_create(const N1cRef &ref, const rdna4n_gem_create_in *in, uint64_t out[4]) {
    if (!in || !out) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    const Place p = place_decide(in->bo_size, in->alignment, in->domains, in->domain_flags);
    if (p.rc != kOk) return static_cast<IOReturn>(p.rc);

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess || !gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return gateRc != kIOReturnSuccess ? gateRc : kIOReturnNotReady;
    }

    const bool isWs = s->ws;
    const bool isApp = s->isApp;
    // With preferred placement on, 2 MiB alignment is asked for in vram_pool_alloc_locked and may be refused.
    const uint64_t align = vram_align2m_on() ? p.align : bo_alloc_align(p.size, p.align, n1c_hugepage_on());
    const bool useDcc = p.dcc && n1c_dcc_on();

    if (p.kind == kPlaceGtt) {
        const GttLimits lim = gtt_limits(host_physmem_bytes(), isWs);
        const uint64_t sysCap = gtt_bo_global_cap(host_cap_now());
        if (p.size > lim.maxBo || would_exceed(s->gttBytes, p.size, lim.cap)) {
            const uint64_t gttBytesSnap = s->gttBytes;
            const bool fullBar = gCtx && rdna4native::g4::is_full_bar_visible(gCtx->gmc.visible_vram_size);
            BoFailStats st {};
            {
                ScopedLock vp(gVramPoolLock);
                st = bo_fail_stats_locked();
            }
            IOLockUnlock(s->lock);
            log_gtt_create_fail(p.size > lim.maxBo ? "gtt_max_bo" : "gtt_session_cap",
                                p, align, in->domains, in->domain_flags,
                                isWs, isApp, fullBar, st,
                                gttBytesSnap, lim.cap, lim.maxBo, sysCap);
            return kIOReturnNoMemory;
        }
        // Reserve global sysmem quota before dropping lock to allocate pages.
        bool sysCapFail = false;
        BoFailStats sysCapStats {};
        {
            ScopedLock vp(gVramPoolLock);
            if (would_exceed(gSysHeldBytes + gSysPendingBytes, p.size, sysCap)) {
                sysCapFail = true;
                sysCapStats = bo_fail_stats_locked();
            } else {
                gSysPendingBytes += p.size;
            }
        }
        if (sysCapFail) {
            const uint64_t gttBytesSnap = s->gttBytes;
            const bool fullBar = gCtx && rdna4native::g4::is_full_bar_visible(gCtx->gmc.visible_vram_size);
            IOLockUnlock(s->lock);
            log_gtt_create_fail("gtt_sys_cap", p, align, in->domains, in->domain_flags,
                                isWs, isApp, fullBar, sysCapStats,
                                gttBytesSnap, lim.cap, lim.maxBo, sysCap);
            return kIOReturnNoMemory;
        }
        const uint32_t savedId = s->id;
        IOLockUnlock(s->lock);

        IOBufferMemoryDescriptor *gmd = nullptr;
        GarnetDmaMapping dma {};
        const IOReturn arc = gtt_alloc_pages(p.size, &gmd, &dma);

        IOLockLock(s->lock);
        const bool sessionAlive = session_unchanged(savedId, s->id) && s->open;
        IOReturn publishRc = sessionAlive ? gpu_gate(s) : kIOReturnAborted;
        bool publishCapFail = false;
        if (publishRc == kIOReturnSuccess && would_exceed(s->gttBytes, p.size, lim.cap)) {
            publishRc = kIOReturnNoMemory;
            publishCapFail = true;
        }
        BoFailStats publishFailStats {};
        {
            ScopedLock vp(gVramPoolLock);
            gSysPendingBytes = gSysPendingBytes >= p.size ? (gSysPendingBytes - p.size) : 0ull;
            if (arc == kIOReturnSuccess && publishRc == kIOReturnSuccess) {
                gSysHeldBytes += p.size;
            } else if (arc == kIOReturnSuccess && publishCapFail) {
                publishFailStats = bo_fail_stats_locked();
            }
        }
        if (arc != kIOReturnSuccess) {
            IOLockUnlock(s->lock);
            return arc;
        }
        if (publishRc != kIOReturnSuccess) {
            uint64_t gttBytesSnap = 0ull;
            bool fullBar = false;
            if (publishCapFail) {
                gttBytesSnap = s->gttBytes;
                fullBar = gCtx && rdna4native::g4::is_full_bar_visible(gCtx->gmc.visible_vram_size);
            }
            DetachedSysMem d {};
            d.gmd       = gmd;
            d.dma       = dma;
            d.hpages    = dma.pages;
            d.pageCount = dma.pageCount;
            IOLockUnlock(s->lock);
            detached_sys_release(d, kRelNormal);
            if (publishCapFail) {
                log_gtt_create_fail("gtt_session_cap_publish",
                                    p, align, in->domains, in->domain_flags,
                                    isWs, isApp, fullBar, publishFailStats,
                                    gttBytesSnap, lim.cap, lim.maxBo, sysCap);
            }
            return publishRc;
        }
        const uint32_t handle = session_alloc_bo_handle(s);
        if (handle == 0u) {
            {
                ScopedLock vp(gVramPoolLock);
                gSysHeldBytes = gSysHeldBytes >= p.size ? (gSysHeldBytes - p.size) : 0ull;
            }
            DetachedSysMem d {};
            d.gmd       = gmd;
            d.dma       = dma;
            d.hpages    = dma.pages;
            d.pageCount = dma.pageCount;
            IOLockUnlock(s->lock);
            detached_sys_release(d, kRelNormal);
            return kIOReturnNoResources;
        }
        Bo &b = s->bo[handle];
        b.kind       = kBoGtt;
        b.uc         = p.uc ? 1u : 0u;
        b.size       = p.size;
        b.flags      = in->domain_flags;
        b.gmd        = gmd;
        b.dma        = dma;
        b.hpages     = dma.pages;
        b.pageCount  = dma.pageCount;
        b.sysCounted = 1u;
        s->gttBytes += p.size;
        telemetry_v2_add_sys(p.size);

        out[0] = handle;
        out[1] = p.size;
        out[2] = RDNA4N_GEM_DOMAIN_GTT;
        out[3] = RDNA4N_PLACED_CPU_MAPPABLE | RDNA4N_PLACED_ZEROED;
        IOLockUnlock(s->lock);
        return kIOReturnSuccess;
    }

    // VRAM allocation: small-BAR prefers non-visible hiPool first to preserve BAR0;
    // full-BAR allocates from the main visible pool first and only spills to hiPool.
    const bool fullBar = rdna4native::g4::is_full_bar_visible(gCtx->gmc.visible_vram_size);
    const bool hiAvail = p.hiOk && gCtx->gmc.vram_alloc_hi.is_inited();
    const bool hiFirst = rdna4native::g4::hi_first(fullBar, p.hiOk) && hiAvail;
    const uint32_t savedId = s->id;
    VRAMAllocation a {};
    bool allocatedHi = false;
    uint32_t failBits = 0u;
    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        uint64_t waitGfx = 0ull;
        uint64_t waitKcq = 0ull;
        {
            ScopedLock vp(gVramPoolLock);
            deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());

            auto tryAllocPools = [&]() {
                failBits = 0u;
                if (hiFirst) {
                    if (!isApp || app_budget_take(s, p.size, false)) {
                        if (vram_pool_alloc_locked(gCtx->gmc, true, p.size, align, &a)) {
                            allocatedHi = true;
                        } else {
                            failBits |= kBoFailHiPool;
                            if (isApp) app_budget_drop(s, p.size, false);
                        }
                    } else {
                        failBits |= kBoFailHiBudget;
                    }
                }
                if (a.size == 0ull) {
                    if (!isApp || app_budget_take(s, p.size, true)) {
                        if (vram_pool_alloc_locked(gCtx->gmc, false, p.size, align, &a)) {
                            allocatedHi = false;
                        } else {
                            failBits |= kBoFailVisPool;
                            if (isApp) app_budget_drop(s, p.size, true);
                        }
                    } else {
                        failBits |= kBoFailVisBudget;
                    }
                }
                if (a.size == 0ull && !hiFirst && hiAvail) {
                    if (!isApp || app_budget_take(s, p.size, false)) {
                        if (vram_pool_alloc_locked(gCtx->gmc, true, p.size, align, &a)) {
                            allocatedHi = true;
                        } else {
                            failBits |= kBoFailHiPool;
                            if (isApp) app_budget_drop(s, p.size, false);
                        }
                    } else {
                        failBits |= kBoFailHiBudget;
                    }
                }
            };
            tryAllocPools();
            if (a.size == 0ull) {
                uint64_t poolWaitGfx = 0ull, poolWaitKcq = 0ull;
                ioaccel_res::flush_recycle_pool_pressure_locked(&poolWaitGfx, &poolWaitKcq);
                tryAllocPools();
                if (a.size == 0ull && attempt == 0u) {
                    if (poolWaitGfx > waitGfx) waitGfx = poolWaitGfx;
                    if (poolWaitKcq > waitKcq) waitKcq = poolWaitKcq;
                }
            }
            if (a.size != 0ull) {
                telemetry_v2_sync_vram(gCtx);
            } else if (attempt == 0u && gDeferredFreeCount > 0u) {
                for (uint32_t di = 0u; di < gDeferredFreeCount; ++di) {
                    if (gDeferredFrees[di].retireGfxSeq > waitGfx) waitGfx = gDeferredFrees[di].retireGfxSeq;
                    if (gDeferredFrees[di].retireKcqSeq > waitKcq) waitKcq = gDeferredFrees[di].retireKcqSeq;
                }
            }
        }
        if (a.size != 0ull) break;
        if (attempt == 0u && (waitGfx != 0ull || waitKcq != 0ull)) {
            // Wait for deferred frees (e.g. pending GL2 WB/INV) to retire, then retry once.
            IOLockUnlock(s->lock);
            uint64_t retired = 0ull;
            IOReturn wrc = kIOReturnSuccess;
            if (waitGfx > gfx_seq_read()) {
                wrc = wait_gfx_seq(waitGfx, kWaitCapNs, &retired);
            }
            if (wrc == kIOReturnSuccess && waitKcq > kcq_seq_read()) {
                wrc = kcq_wait(waitKcq, kWaitCapNs, &retired);
            }
            if (wrc != kIOReturnSuccess) {
                BoFailStats st {};
                {
                    ScopedLock vp(gVramPoolLock);
                    st = bo_fail_stats_locked();
                }
                log_bo_create_fail("vram_wait_failed", p, align, in->domains, in->domain_flags,
                                   isWs, isApp, fullBar, st, failBits);
                return kIOReturnNoMemory;
            }
            IOLockLock(s->lock);
            if (!session_unchanged(savedId, s->id) || !s->open || n1c_hung()) {
                IOLockUnlock(s->lock);
                return kIOReturnAborted;
            }
            continue;
        }
        BoFailStats st {};
        {
            ScopedLock vp(gVramPoolLock);
            st = bo_fail_stats_locked();
        }
        const char *reason = bo_fail_reason(failBits);
        IOLockUnlock(s->lock);
        log_bo_create_fail(reason, p, align, in->domains, in->domain_flags,
                           isWs, isApp, fullBar, st, failBits);
        return kIOReturnNoMemory;
    }

    // Fail fast if session BO handle table is already exhausted before zeroing VRAM.
    if (s->boFreeTop == 0u) {
        ScopedLock vp(gVramPoolLock);
        vram_pool_free_locked(gCtx->gmc, allocatedHi, a);
        if (isApp) app_budget_drop(s, p.size, !allocatedHi);
        telemetry_v2_sync_vram(gCtx);
        IOLockUnlock(s->lock);
        return kIOReturnNoResources;
    }

    const uint64_t mc = a.gpu_va;
    const BoZeroKind zk = bo_zero_kind(!allocatedHi, useDcc);

    // Unconditionally zero EVERY newly allocated VRAM BO OUTSIDE all locks BEFORE
    // publishing s->boUsed[handle] = 1 to prevent cross-process VRAM disclosure.
    IOLockUnlock(s->lock);

    IOReturn zrc = kIOReturnSuccess;
    if (gCtx && gCtx->dev) {
        if (zk == kBoZeroBar0) {
            const uint64_t off = mc - gCtx->gmc.vram_start;
            if (bar0_range_ok(*gCtx->dev, off, a.size)) {
                bar0_memset_vram(*gCtx->dev, off, 0u, a.size);
                storeFence();
                (void)gmc_hdp_flush(*gCtx->dev);
            } else {
                zrc = bo_zero_sdma_unlocked(mc, a.size);
                if (zrc != kIOReturnSuccess &&
                    zrc != kIOReturnTimeout &&
                    !gCtx->sdma.instance[0].unresolved_fence) {
                    zrc = bo_zero_gfx_pt_unlocked(mc, a.size, /*dcc=*/false);
                }
            }
        } else if (zk == kBoZeroSdma) {
            zrc = bo_zero_sdma_unlocked(mc, a.size);
            if (zrc != kIOReturnSuccess &&
                zrc != kIOReturnTimeout &&
                !gCtx->sdma.instance[0].unresolved_fence) {
                zrc = bo_zero_gfx_pt_unlocked(mc, a.size, /*dcc=*/false);
            }
        } else {
            zrc = bo_zero_gfx_pt_unlocked(mc, a.size, /*dcc=*/true);
        }
    } else {
        zrc = kIOReturnNotReady;
    }

    IOLockLock(s->lock);
    const bool alive = session_unchanged(savedId, s->id) && s->open && !n1c_hung();
    const uint32_t handle = (zrc == kIOReturnSuccess && alive) ? session_alloc_bo_handle(s) : 0u;
    if (handle == 0u) {
        const bool sdmaUnconf = gCtx && (gCtx->sdma.instance[0].unresolved_fence ||
                                         gCtx->sdma.instance[0].dma_unconfirmed);
        const bool quarantineZero = (zrc == kIOReturnTimeout) ||
                                    (zrc != kIOReturnSuccess && sdmaUnconf);
        {
            ScopedLock vp(gVramPoolLock);
            if (!n1c_hung() && !quarantineZero && gCtx) {
                vram_pool_free_locked(gCtx->gmc, allocatedHi, a);
                telemetry_v2_sync_vram(gCtx);
            }
            if (isApp) app_budget_drop(s, p.size, !allocatedHi);
        }
        if (quarantineZero) {
            const uint32_t leakedBos = __atomic_add_fetch(&gFlushLeakBos, 1u, __ATOMIC_ACQ_REL);
            const uint64_t leakedBytes = __atomic_add_fetch(&gFlushLeakBytes, a.size, __ATOMIC_ACQ_REL);
            RDNA4LOG("n1c: BoCreate slot %u zero timed out/unconfirmed (rc=0x%x, %llu KiB at mc 0x%llx); quarantining (%u BOs, %llu KiB leaked)",
                     s->slot, static_cast<uint32_t>(zrc), (unsigned long long)(a.size >> 10),
                     (unsigned long long)mc, leakedBos, (unsigned long long)(leakedBytes >> 10));
        }
        IOLockUnlock(s->lock);
        if (zrc != kIOReturnSuccess) return zrc;
        return alive ? kIOReturnNoResources : kIOReturnAborted;
    }

    Bo &b = s->bo[handle];
    b.kind       = allocatedHi ? kBoHi : kBoVis;
    b.uc         = p.uc ? 1u : 0u;
    b.dcc        = useDcc ? 1u : 0u;
    b.size       = p.size;
    b.mc         = mc;
    b.flags      = in->domain_flags;
    b.vram       = a;
    b.visCounted = allocatedHi ? 0u : 1u;
    b.budgeted   = isApp ? 1u : 0u;
    if (allocatedHi) s->hiBytes += p.size;
    else             s->visBytes += p.size;
    IOLockUnlock(s->lock);

    const uint32_t placementBits =
        (allocatedHi ? RDNA4N_PLACED_HI_POOL
                     : (useDcc ? 0u : RDNA4N_PLACED_CPU_MAPPABLE)) |
        RDNA4N_PLACED_ZEROED;
    out[0] = handle;
    out[1] = p.size;
    out[2] = RDNA4N_GEM_DOMAIN_VRAM;
    out[3] = placementBits;
    return kIOReturnSuccess;
}

IOReturn n1c_bo_free(const N1cRef &ref, uint64_t handle64) {
    if (handle64 == 0ull || handle64 >= RDNA4N_MAX_BOS) return kIOReturnBadArgument;
    const uint32_t handle = static_cast<uint32_t>(handle64);

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    if (!s->boUsed[handle]) {
        IOLockUnlock(s->lock);
        return kIOReturnNotFound;
    }
    if (s->bo[handle].umqPinCount > 0u) {
        IOLockUnlock(s->lock);
        return kIOReturnBusy;
    }
    if (!n1c_hung()) {
        const Bo &b0 = s->bo[handle];
        const uint32_t mrc = rdna4native::g2::bofree_mapping_rc(
            multi_on(),
            b0.kind == kBoVis,
            b0.vmd != nullptr,
            b0.vmd ? static_cast<uint32_t>(b0.vmd->getRetainCount()) : 0u);
        if (mrc != kOk) {
            RDNA4LOG("n1c: BoFree refused (Busy): slot %u BO %u still CPU-mapped (%d refs)",
                     s->slot, handle, b0.vmd->getRetainCount());
            IOLockUnlock(s->lock);
            return static_cast<IOReturn>(mrc);
        }
    }

    // 1. If BO is mapped anywhere in GPU VA space or is the user fence of a running SDMA job,
    //    drain session GPU work, unmap all intervals belonging to this handle, and flush TLB
    //    BEFORE releasing memory!
    //    Retry transient wait / TLB-flush failures boundedly before failing closed to kRelLeak.
    bool waitOk = true;
    bool tlbFlushOk = true;
    IOReturn waitRc = kIOReturnSuccess;
    IOReturn flushRc = kIOReturnSuccess;
    const bool sdmaFencePending = !gSdmaUserRings.isSeqRetired(s->bo[handle].sdmaFenceSeq);
    if (rdna4native::g2::bofree_needs_drain(s->bo[handle].mapCount, sdmaFencePending)) {
        const uint64_t drainDeadlineNs = n1c_busy_drain_deadline();
        for (uint32_t attempt = 0u; ; ++attempt) {
            waitRc = own_wait(s, kWaitCapNs, drainDeadlineNs);
            waitOk = (waitRc == kIOReturnSuccess);
            // A pending suspend waits for this call: do not retry.
            const bool giveUp = n1c_hung() || gPmBarrier.phase() != garnets3::BarrierPhase::Open;
            if (!rdna4native::g2::bofree_retry_flush(giveUp, waitOk, attempt)) break;
            IODelay(200);
        }
        // The session's jobs are still running (not reset, not hung): unmapping now would make
        // them fault. Keep the BO as it is; it can be freed again or goes when the session closes.
        if (!waitOk && !n1c_hung() && session_work_pending(s)) {
            RDNA4LOG("n1c: BoFree refused (Busy): slot %u BO %u GPU still working (wait=0x%x)",
                     s->slot, handle, static_cast<uint32_t>(waitRc));
            IOLockUnlock(s->lock);
            return kIOReturnBusy;
        }
        if (s->rootPa != 0ull && s->maps && s->vaOrder) {
            ScopedLock vp(gVramPoolLock);
            PtMem mem{ s };
            for (uint32_t i = 0u; i < s->vaCount; ++i) {
                const VaEnt &e = s->maps[s->vaOrder[i]];
                if (e.handle == handle) {
                    pt_unmap(s->rootPa, va_canonicalize(e.start), e.size >> kPageShift, mem);
                    vram_low_va_release_range(s->lowVa, e.start, e.size);
                }
            }
            storeFence();
        }
        (void)va_idx_remove_handle(s->maps, s->vaOrder, s->vaCount, s->vaFreeHint, handle);
        s->bo[handle].mapCount = 0u;
        session_invalidate_exec_hints(s);
        if (waitOk) {
            for (uint32_t attempt = 0u; ; ++attempt) {
                flushRc = session_flush_if_bound(s);
                tlbFlushOk = (flushRc == kIOReturnSuccess);
                if (!rdna4native::g2::bofree_retry_flush(n1c_hung(), tlbFlushOk, attempt)) break;
                IODelay(200);
            }
        }
    }

    const bool flushLeak = rdna4native::g2::bofree_release_leaks(n1c_hung(), waitOk, tlbFlushOk);
    if (flushLeak && (!waitOk || !tlbFlushOk)) {
        const Bo &bl = s->bo[handle];
        const uint32_t leakedBos = __atomic_add_fetch(&gFlushLeakBos, 1u, __ATOMIC_ACQ_REL);
        const uint64_t leakedBytes = __atomic_add_fetch(&gFlushLeakBytes, bl.size, __ATOMIC_ACQ_REL);
        RDNA4LOG("n1c: BoFree slot %u BO %u (%llu KiB at mc 0x%llx) drain/flush failed (wait=0x%x flush=0x%x hung=%u); quarantining (%u BOs, %llu KiB leaked)",
                 s->slot, handle, (unsigned long long)(bl.size >> 10),
                 (unsigned long long)bl.mc, static_cast<uint32_t>(waitRc),
                 static_cast<uint32_t>(flushRc), n1c_hung() ? 1u : 0u,
                 leakedBos, (unsigned long long)(leakedBytes >> 10));
    }
    const uint32_t mode = flushLeak ? kRelLeak : kRelNormal;
    DetachedSysMem detached {};
    bo_release_locked(s, handle, mode, &detached);
    IOLockUnlock(s->lock);

    detached_sys_release(detached, mode);
    return kIOReturnSuccess;
}

IOReturn n1c_bo_import_host(const N1cRef &ref, task_t task, uint64_t hostVa,
                            uint64_t size, uint64_t flags, uint64_t gpuVa, uint64_t out[4]) {
    if (!out || !task) return kIOReturnBadArgument;
    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;
    const IOReturn gateRc = gpu_gate(s);
    if (gateRc != kIOReturnSuccess || !gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        const IOReturn rc = gateRc != kIOReturnSuccess ? gateRc : kIOReturnNotReady;
        log_host_import_refused(rc, size, "gpu_gate");
        return rc;
    }

    const uint64_t sysCap = host_cap_now();
    ImportChk chk {};
    {
        ScopedLock vp(gVramPoolLock);
        chk = import_check_sys(hostVa, size, flags, gpuVa, gSysHeldBytes + gSysPendingBytes, sysCap);
        if (chk.rc != kOk) {
            IOLockUnlock(s->lock);
            const IOReturn rc = static_cast<IOReturn>(chk.rc);
            log_host_import_refused(rc, size, (chk.rc == kNoMemory) ? "sys_cap" : "args_check");
            return rc;
        }
        if (gPciBarCount == 0u) {
            IOLockUnlock(s->lock);
            log_host_import_refused(kIOReturnNotPermitted, size, "no_pci_bars");
            return kIOReturnNotPermitted;
        }
        // Reserve quota before dropping locks to wire caller pages.
        gSysPendingBytes += size;
    }
    const uint32_t savedId = s->id;
    IOLockUnlock(s->lock);

    // Wire caller pages with InOut first, falling back to device-read-only (kIODirectionOut)
    // for read-only CoreAnimation client backing (AssetCatalog icons/glyphs).
    bool hostRo = false;
    IOMemoryDescriptor *hmd = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(hostVa), static_cast<mach_vm_size_t>(size),
        kIODirectionInOut, task);
    IOReturn prepRc = hmd ? hmd->prepare(kIODirectionInOut) : kIOReturnNoMemory;
    if (prepRc != kIOReturnSuccess) {
        if (hmd) { hmd->release(); hmd = nullptr; }
        hmd = IOMemoryDescriptor::withAddressRange(
            static_cast<mach_vm_address_t>(hostVa), static_cast<mach_vm_size_t>(size),
            kIODirectionOut, task);
        prepRc = hmd ? hmd->prepare(kIODirectionOut) : kIOReturnNoMemory;
        hostRo = true;
    }

    auto rollbackPending = [size]() {
        ScopedLock vp(gVramPoolLock);
        gSysPendingBytes = gSysPendingBytes >= size ? (gSysPendingBytes - size) : 0ull;
    };

    if (prepRc != kIOReturnSuccess || !hmd) {
        if (hmd) hmd->release();
        rollbackPending();
        const IOReturn rc = prepRc != kIOReturnSuccess ? prepRc : kIOReturnNoMemory;
        log_host_import_refused(rc, size, "wire_prepare");
        return rc;
    }

    // Snapshot latched PCI BARs outside IODMACommand::prepare() for non-IOMMU ramtop guard.
    constexpr size_t kPciBarsSnapBytes = sizeof(PciBar) * kMaxPciBars;
    auto *pciBarsSnap = static_cast<PciBar *>(IOMalloc(kPciBarsSnapBytes));
    if (!pciBarsSnap) {
        hmd->complete(hostRo ? kIODirectionOut : kIODirectionInOut);
        hmd->release();
        rollbackPending();
        log_host_import_refused(kIOReturnNoMemory, size, "pci_snap_nomem");
        return kIOReturnNoMemory;
    }
    bzero(pciBarsSnap, kPciBarsSnapBytes);
    uint32_t pciBarCountSnap = 0u;
    {
        ScopedLock tbl(gSessionTableLock);
        pciBarCountSnap = gPciBarCount <= kMaxPciBars ? gPciBarCount : kMaxPciBars;
        for (uint32_t i = 0u; i < pciBarCountSnap; ++i) {
            pciBarsSnap[i] = gPciBars[i];
        }
    }

    const uint64_t dramTop = __atomic_load_n(&gHostDramTop, __ATOMIC_ACQUIRE);
    GarnetDmaMapping dma {};
    const kern_return_t mkr = dma.mapScatterGather(
        hmd, 0ull, size, garnet_dma::kGpuDmaAddressBits,
        /*checkPciBars=*/true, pciBarsSnap, pciBarCountSnap, dramTop);
    IOFree(pciBarsSnap, kPciBarsSnapBytes);
    if (mkr != kIOReturnSuccess || !dma.valid() || dma.pageCount != static_cast<uint32_t>(chk.pages)) {
        dma.release();
        hmd->complete(hostRo ? kIODirectionOut : kIODirectionInOut);
        hmd->release();
        rollbackPending();
        const IOReturn rc = (mkr != kIOReturnSuccess) ? mkr : kIOReturnNotAligned;
        log_host_import_refused(rc, size, (mkr != kIOReturnSuccess) ? "dma_map_sg" : "dma_page_count");
        return rc;
    }

    // Re-acquire session lock, commit reservation, install BO, and optionally map at gpuVa.
    IOLockLock(s->lock);
    const bool alive = session_unchanged(savedId, s->id) && s->open && !n1c_hung();
    {
        ScopedLock vp(gVramPoolLock);
        gSysPendingBytes = gSysPendingBytes >= size ? (gSysPendingBytes - size) : 0ull;
        if (alive) gSysHeldBytes += size;
    }
    if (!alive) {
        IOLockUnlock(s->lock);
        dma.release();
        hmd->complete(hostRo ? kIODirectionOut : kIODirectionInOut);
        hmd->release();
        log_host_import_refused(kIOReturnAborted, size, "session_closed_or_hung");
        return kIOReturnAborted;
    }

    const uint32_t handle = session_alloc_bo_handle(s);
    if (handle == 0u) {
        {
            ScopedLock vp(gVramPoolLock);
            gSysHeldBytes = gSysHeldBytes >= size ? (gSysHeldBytes - size) : 0ull;
        }
        IOLockUnlock(s->lock);
        dma.release();
        hmd->complete(hostRo ? kIODirectionOut : kIODirectionInOut);
        hmd->release();
        log_host_import_refused(kIOReturnNoResources, size, "bo_table_full");
        return kIOReturnNoResources;
    }

    Bo &b = s->bo[handle];
    b.kind       = kBoHost;
    b.hro        = hostRo ? 1u : 0u;
    b.size       = size;
    b.hmd        = hmd;
    b.dma        = dma;
    b.hpages     = dma.pages;
    b.pageCount  = dma.pageCount;
    b.sysCounted = 1u;
    s->hostBytes += size;
    telemetry_v2_add_sys(size);

    if (gpuVa != 0ull) {
        if (va_idx_overlap(s->maps, s->vaOrder, s->vaCount, chk.gpuStripped, size) >= 0 ||
            s->vaCount >= kMaxMaps) {
            DetachedSysMem d {};
            bo_release_locked(s, handle, kRelNormal, &d);
            IOLockUnlock(s->lock);
            detached_sys_release(d, kRelNormal);
            log_host_import_refused(kIOReturnExclusiveAccess, size, "va_overlap_or_full");
            return kIOReturnExclusiveAccess;
        }
        const uint32_t effFlags = host_vm_flags(static_cast<uint32_t>(flags), hostRo);
        const uint64_t lf = leaf_flags(effFlags, false, true, false);
        uint32_t ptRc = kOk;
        PtMem mem{ s };
        {
            ScopedLock vp(gVramPoolLock);
            ptRc = pt_map_pages_tx(s->rootPa, va_canonicalize(chk.gpuStripped), chk.pages, b.hpages, lf, mem);
            storeFence();
            if (ptRc != kOk) mem.hold_rollback();
        }
        if (ptRc != kOk) {
            session_settle_rollback(s, mem);
            DetachedSysMem d {};
            bo_release_locked(s, handle, kRelNormal, &d);
            IOLockUnlock(s->lock);
            detached_sys_release(d, kRelNormal);
            const IOReturn rc = static_cast<IOReturn>(ptRc);
            log_host_import_refused(rc, size, "pt_map_tx");
            return rc;
        }
        const uint32_t slot = va_idx_alloc_slot(s->maps, kMaxMaps, s->vaFreeHint);
        va_idx_insert_at(s->maps, s->vaOrder, s->vaCount, s->vaHighWater, slot,
                         VaEnt{ chk.gpuStripped, size, 0ull, handle, effFlags });
        vram_low_va_reserve_fixed(s->lowVa, chk.gpuStripped, size);
        b.mapCount = 1u;
        session_invalidate_exec_hints(s);
        (void)session_flush_if_bound(s);
    }

    out[0] = handle;
    out[1] = size;
    out[2] = (gpuVa != 0ull) ? va_canonicalize(chk.gpuStripped) : 0ull;
    out[3] = RDNA4N_PLACED_HOST_IMPORT;
    IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

IOReturn n1c_memory_for_handle(const N1cRef &ref, uint32_t handle, IOOptionBits *options,
                               IOMemoryDescriptor **memory) {
    if (!memory) return kIOReturnBadArgument;
    *memory = nullptr;

    const uint32_t action = garnet_mem_map_classify(handle, RDNA4N_MAX_BOS);
    if (action == GARNET_MEM_ACTION_REFUSE_BAR2) {
        // Hard security boundary: BAR2 Page 0 contains every kernel doorbell (NBIF 6.3.1
        // S2A_DOORBELL_PORT2_RANGE_SIZE <= 1020 B < 4 KiB). Never mmap BAR2 into userspace.
        return kIOReturnNotPermitted;
    }
    if (action == GARNET_MEM_ACTION_BAD_ARG) {
        return kIOReturnBadArgument;
    }

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;

    if (action == GARNET_MEM_ACTION_MAP_SEQNO) {
        if (!s->seqnoMd || !s->seqnoPage) {
            IOLockUnlock(s->lock);
            return kIOReturnNotReady;
        }
        n1c_session_seqno_publish_locked(s);
        s->seqnoMd->retain();
        *memory = s->seqnoMd;
        if (options) {
            *options = garnet_seqno_page_map_options(
                static_cast<uint32_t>(*options), kIOMapReadOnly, kIOMapCacheMask);
        }
        IOLockUnlock(s->lock);
        return kIOReturnSuccess;
    }

    if (action == GARNET_MEM_ACTION_MAP_TIMELINE_RO) {
        if (!s->timelineRoMd || !s->timelineRoPage) {
            IOLockUnlock(s->lock);
            return kIOReturnNotReady;
        }
        s->timelineRoMd->retain();
        *memory = s->timelineRoMd;
        if (options) {
            *options = garnet_seqno_page_map_options(
                static_cast<uint32_t>(*options), kIOMapReadOnly, kIOMapCacheMask);
        }
        IOLockUnlock(s->lock);
        return kIOReturnSuccess;
    }

    if (action == GARNET_MEM_ACTION_MAP_UMQ_DB) {
        if (!gCtx || !gCtx->dev || gCtx->dev->bar2Phys == 0ull) {
            IOLockUnlock(s->lock);
            return kIOReturnNotReady;
        }
        const uint64_t sessTok = make_session_token(ref);
        const uint64_t bar2Phys = gCtx->dev->bar2Phys;
        const uint64_t bar2Size = gCtx->dev->bar2Size;
        IOLockUnlock(s->lock);

        uint64_t dbByteOff = 0ull;
        uint64_t dbLen = 0ull;
        const IOReturn lrc = gMesUmq.lookupSessionDoorbellPage(sessTok, &dbByteOff, &dbLen);
        if (lrc != kIOReturnSuccess) return lrc;
        if (!garnet_umq_bar2_subrange_safe(dbByteOff, dbLen, bar2Size) ||
            bar2Phys > ~0ull - dbByteOff) {
            return kIOReturnNotPermitted;
        }
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
            static_cast<IOPhysicalAddress>(bar2Phys + dbByteOff),
            static_cast<IOByteCount>(dbLen), kIODirectionInOut);
        if (!md) return kIOReturnNoMemory;
        *memory = md;
        if (options) {
            *options = (*options & ~kIOMapCacheMask) | kIOMapInhibitCache;
        }
        return kIOReturnSuccess;
    }

    if (!s->boUsed[handle] || !gCtx || !gCtx->dev) {
        IOLockUnlock(s->lock);
        return kIOReturnNotFound;
    }
    Bo &b = s->bo[handle];
    if (b.kind == kBoHost || b.kind == kBoHi || b.dcc || b.sharedVramBo != nullptr) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }

    if (b.kind == kBoGtt) {
        if (!b.gmd) { IOLockUnlock(s->lock); return kIOReturnNotReady; }
        b.gmd->retain();
        *memory = b.gmd;
        IOLockUnlock(s->lock);
        return kIOReturnSuccess;
    }

    // Visible VRAM: enforce strict 64-bit CPU mapping bounds before creating BAR0 sub-descriptor.
    uint64_t mapPhys = 0ull;
    const uint64_t vramBytes = gCtx->gmc.real_vram_size;
    if (!rdna4rebar::cpu_map_vram_ok(b.mc, b.size, gCtx->gmc.vram_start,
                                     gCtx->dev->vramBase, rdna4rebar::kVisAllocOffset,
                                     gCtx->dev->vramLimit, gCtx->dev->bar0Size,
                                     gCtx->dev->bar0Phys, vramBytes, &mapPhys)) {
        IOLockUnlock(s->lock);
        return kIOReturnNotPermitted;
    }
    if (!b.vmd) {
        IODeviceMemory *created = IODeviceMemory::withRange(
            static_cast<IOPhysicalAddress>(mapPhys),
            static_cast<IOByteCount>(b.size));
        if (created && created->getLength() != b.size) {
            created->release();
            created = nullptr;
        }
        b.vmd = created;
        if (!b.vmd) {
            IOLockUnlock(s->lock);
            return kIOReturnNoMemory;
        }
    }
    b.userMapped = 1u;
    b.vmd->retain();
    *memory = b.vmd;
    if (options) {
        *options = (*options & ~kIOMapCacheMask) |
                   (b.uc ? kIOMapInhibitCache : kIOMapWriteCombineCache);
    }
    IOLockUnlock(s->lock);
    return kIOReturnSuccess;
}

uint32_t n1c_live_user_bar0_mmap_count() {
    // XNU drops b.vmd's retain count directly on IOConnectUnmapMemory64 without a
    // kext callback; scan live descriptors under Session::lock for ground truth.
    uint32_t live = 0u;
    for (uint32_t i = 0u; i < kMaxSessions; ++i) {
        Session *s = __atomic_load_n(&gSlot[i], __ATOMIC_ACQUIRE);
        if (!s || !s->lock) continue;
        IOLockLock(s->lock);
        if (__atomic_load_n(&s->open, __ATOMIC_ACQUIRE) && s->boUsed && s->bo) {
            for (uint32_t h = 1u; h < RDNA4N_MAX_BOS; ++h) {
                if (!s->boUsed[h]) continue;
                const Bo &b = s->bo[h];
                if (b.kind == kBoVis && b.vmd && b.vmd->getRetainCount() > 1) {
                    ++live;
                }
            }
        }
        IOLockUnlock(s->lock);
    }
    live += __atomic_load_n(&gMappedLeakBos, __ATOMIC_ACQUIRE);
    __atomic_store_n(&gLiveUserBar0Mmaps, live, __ATOMIC_RELEASE);
    return live;
}

// ---- Exclusive kernel VRAM pool helpers (VCN / vramstat / bartest) ---------
bool n1c_vram_alloc_excl(BringupContext &ctx, uint64_t bytes, uint64_t align, VRAMAllocation *out) {
    if (!out) return false;
    n1c_ensure_locks();
    ScopedLock vp(gVramPoolLock);
    deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());
    const bool ok = vram_pool_alloc_locked(ctx.gmc, false, bytes, align, out);
    if (ok) telemetry_v2_sync_vram(&ctx);
    return ok;
}

bool n1c_vram_alloc_at_excl(BringupContext &ctx, uint64_t mcAddr, uint64_t bytes, VRAMAllocation *out) {
    if (!out) return false;
    n1c_ensure_locks();
    ScopedLock vp(gVramPoolLock);
    const bool ok = ctx.gmc.vram_alloc.alloc_at(mcAddr, bytes, out);
    if (ok) telemetry_v2_sync_vram(&ctx);
    return ok;
}

void n1c_vram_free_excl(BringupContext &ctx, const VRAMAllocation &a) {
    if (a.size == 0ull) return;
    n1c_ensure_locks();
    ScopedLock vp(gVramPoolLock);
    vram_pool_free_locked(ctx.gmc, a.slab_hi != 0u, a);
    telemetry_v2_sync_vram(&ctx);
}

void n1c_vram_free_bytes_excl(BringupContext &ctx, uint64_t *visFree, uint64_t *hiFree) {
    n1c_ensure_locks();
    ScopedLock vp(gVramPoolLock);
    deferred_frees_drain_locked(gfx_seq_read(), kcq_seq_read());
    if (visFree) {
        const uint64_t rangeFree = ctx.gmc.vram_alloc.is_inited() ? ctx.gmc.vram_alloc.bytes_free() : 0ull;
        *visFree = rangeFree + vram_slab_free_bytes_locked(ctx.gmc, false);
    }
    if (hiFree) {
        const uint64_t rangeFree = ctx.gmc.vram_alloc_hi.is_inited() ? ctx.gmc.vram_alloc_hi.bytes_free() : 0ull;
        *hiFree = rangeFree + vram_slab_free_bytes_locked(ctx.gmc, true);
    }
}

// ---- S3 / BACO VRAM Eviction & Restore -------------------------------------
void s3_evict_discard_locked() {
    if (gS3Evict) {
        for (uint32_t i = 0u; i < gS3EvictCount; ++i) {
            if (gS3Evict[i].md) {
                gS3Evict[i].md->complete(kIODirectionInOut);
                gS3Evict[i].md->release();
                gS3Evict[i].md = nullptr;
            }
        }
        if (gS3EvictCap != 0u) {
            IOFree(gS3Evict, static_cast<size_t>(gS3EvictCap) * sizeof(S3EvictChunk));
        }
        gS3Evict = nullptr;
        gS3EvictCap = 0u;
    }
    gS3EvictCount = 0u;
    gS3EvictBytes = 0ull;
}

void n1c_s3_discard_evicted() {
    if (!n1c_ensure_locks()) return;
    ScopedLock vp(gVramPoolLock);
    s3_evict_discard_locked();
}

IOReturn n1c_s3_evict_vram(BringupContext &ctx, uint64_t *outBytes, uint32_t *outChunks,
                           bool pageTablesOnly) {
    if (outBytes) *outBytes = 0ull;
    if (outChunks) *outChunks = 0u;
    if (!ctx.dev) return kIOReturnNotReady;
    if (!n1c_ensure_locks()) return kIOReturnNoMemory;

    struct S3EvictRange {
        uint64_t mc;
        uint64_t size;
        bool     hi;
        bool     dcc;
        uint8_t  dccMaxBlock;
    };
    S3EvictRange *ranges = nullptr;
    uint32_t rangeCount = 0u;
    uint32_t rangeCap = 0u;
    auto freeRanges = [&]() {
        if (ranges && rangeCap != 0u) {
            IOFree(ranges, static_cast<size_t>(rangeCap) * sizeof(S3EvictRange));
        }
        ranges = nullptr;
        rangeCount = 0u;
        rangeCap = 0u;
    };
    auto pushRange = [&](uint64_t mc, uint64_t size, bool hi,
                         bool dcc = false,
                         uint8_t dccMaxBlock = kSDMA7DccMaxBlock256B) -> bool {
        if (size == 0ull) return true;
        for (uint32_t j = 0u; j < rangeCount; ++j) {
            if (ranges[j].mc == mc) {
                if (size > ranges[j].size) ranges[j].size = size;
                if (dcc) {
                    ranges[j].dcc = true;
                    ranges[j].dccMaxBlock = dccMaxBlock;
                }
                return true;
            }
        }
        if (rangeCount == rangeCap) {
            const uint32_t newCap = (rangeCap == 0u) ? 64u : (rangeCap * 2u);
            if (newCap <= rangeCap) return false;
            auto *grown = static_cast<S3EvictRange *>(
                IOMalloc(static_cast<size_t>(newCap) * sizeof(S3EvictRange)));
            if (!grown) return false;
            if (ranges && rangeCount != 0u) {
                memcpy(grown, ranges, static_cast<size_t>(rangeCount) * sizeof(S3EvictRange));
            }
            if (ranges && rangeCap != 0u) {
                IOFree(ranges, static_cast<size_t>(rangeCap) * sizeof(S3EvictRange));
            }
            ranges = grown;
            rangeCap = newCap;
        }
        ranges[rangeCount++] = S3EvictRange{ mc, size, hi, dcc, dccMaxBlock };
        return true;
    };

    // Discard Volatile/Empty purgeable shared VRAM BOs first during quiesced S3
    // (after MES UMQs and rings have stopped) and collect every NonVolatile live
    // GarnetSharedVramBo (including orphaned shared BOs) before session scan.
    uint64_t s3PurgedBytes = 0ull;
    uint32_t s3PurgedBos   = 0u;
    auto pushSharedCb = [](void *pCtx, uint64_t mc, uint64_t sz, bool hi,
                           bool dcc, uint8_t dccMaxBlock) -> bool {
        auto *fn = static_cast<decltype(pushRange) *>(pCtx);
        return (*fn)(mc, sz, hi, dcc, dccMaxBlock);
    };
    if (!pageTablesOnly &&
        !ioaccel_res::s3_collect_vram_ranges(pushSharedCb, &pushRange,
                                             &s3PurgedBytes, &s3PurgedBos)) {
        freeRanges();
        return kIOReturnNoMemory;
    }

    // Snapshot session slots under gSessionTableLock, then collect each session's live VRAM
    // BO ranges under s->lock (Rank 1) before taking gVramPoolLock (Rank 2) so concurrent
    // n1c_close() cannot free s->bo / s->boUsed mid-scan. Heap-allocate the 256-slot
    // snapshot to stay well under the kernel stack-frame limit.
    constexpr size_t kSlotsBytes = static_cast<size_t>(kMaxSessions) * sizeof(Session *);
    auto **slots = static_cast<Session **>(IOMalloc(kSlotsBytes));
    if (!slots) {
        freeRanges();
        return kIOReturnNoMemory;
    }
    bzero(slots, kSlotsBytes);
    {
        ScopedLock tbl(gSessionTableLock);
        for (uint32_t i = 0u; i < kMaxSessions; ++i) {
            slots[i] = gSlot[i];
        }
    }
    for (uint32_t i = 0u; !pageTablesOnly && i < kMaxSessions; ++i) {
        Session *s = slots[i];
        if (!s || !s->lock) continue;
        ScopedLock sl(s->lock);
        if (!s->open || !s->boUsed || !s->bo) continue;
        if (s->bufIbVram.size != 0ull && !pushRange(s->bufIbVram.gpu_va, s->bufIbVram.size, false)) {
            IOFree(slots, kSlotsBytes);
            freeRanges();
            return kIOReturnNoMemory;
        }
        for (uint32_t h = 1u; h < RDNA4N_MAX_BOS; ++h) {
            if (s->boUsed[h] && s->bo[h].sharedVramBo == nullptr &&
                (s->bo[h].kind == kBoVis || s->bo[h].kind == kBoHi)) {
                if (!pushRange(s->bo[h].mc, s->bo[h].size, s->bo[h].kind == kBoHi,
                               s->bo[h].dcc != 0u, kSDMA7DccMaxBlock256B)) {
                    IOFree(slots, kSlotsBytes);
                    freeRanges();
                    return kIOReturnNoMemory;
                }
            }
        }
    }
    IOFree(slots, kSlotsBytes);

    // Snapshot global parked-root + PT arena reserve blocks and discard any prior
    // eviction buffer under gVramPoolLock, then drop gVramPoolLock BEFORE running
    // IOBufferMemoryDescriptor::prepare() / GarnetDmaMapping::mapScatterGather() so
    // IODMACommand::prepare()/complete() never executes under Ranks 0..4.
    S3EvictChunk *staleEvict = nullptr;
    uint32_t staleCap = 0u;
    uint32_t staleCount = 0u;
    {
        ScopedLock vp(gVramPoolLock);
        staleEvict    = gS3Evict;
        staleCap      = gS3EvictCap;
        staleCount    = gS3EvictCount;
        gS3Evict      = nullptr;
        gS3EvictCap   = 0u;
        gS3EvictCount = 0u;
        gS3EvictBytes = 0ull;

        if (gParkRootVram.size != 0ull && !pushRange(gParkRootVram.gpu_va, gParkRootVram.size, false)) {
            freeRanges();
            if (staleEvict) {
                gS3Evict = staleEvict; gS3EvictCap = staleCap; gS3EvictCount = staleCount;
            }
            return kIOReturnNoMemory;
        }
        for (uint32_t i = 0u; i < gPtN; ++i) {
            if (gPt[i].size != 0ull && !pushRange(gPt[i].gpu_va, gPt[i].size, false)) {
                freeRanges();
                if (staleEvict) {
                    gS3Evict = staleEvict; gS3EvictCap = staleCap; gS3EvictCount = staleCount;
                }
                return kIOReturnNoMemory;
            }
        }
    }
    auto freeChunkArray = [](S3EvictChunk *arr, uint32_t count, uint32_t cap) {
        if (!arr) return;
        for (uint32_t i = 0u; i < count; ++i) {
            if (arr[i].md) {
                arr[i].md->complete(kIODirectionInOut);
                arr[i].md->release();
                arr[i].md = nullptr;
            }
        }
        if (cap != 0u) {
            IOFree(arr, static_cast<size_t>(cap) * sizeof(S3EvictChunk));
        }
    };
    freeChunkArray(staleEvict, staleCount, staleCap);

    // Pre-count total bytes and exact chunk descriptors needed (supports 32 GiB R9700 & >1024 BOs).
    uint64_t totalNeed = 0ull;
    uint32_t totalChunks = 0u;
    for (uint32_t i = 0u; i < rangeCount; ++i) {
        totalNeed += ranges[i].size;
        uint64_t off = 0ull;
        while (off < ranges[i].size) {
            const uint64_t cl = garnets3::eviction_chunk_len(ranges[i].size, off);
            if (cl == 0ull || totalChunks == UINT32_MAX) {
                freeRanges();
                return kIOReturnNoResources;
            }
            ++totalChunks;
            off += cl;
        }
    }

    const auto bud = garnets3::check_eviction_budget(totalNeed, host_physmem_bytes());
    if (!bud.ok) {
        freeRanges();
        return kIOReturnNoMemory;
    }

    if (totalChunks == 0u) {
        if (s3PurgedBos > 0u) {
            RDNA4LOG("n1c_s3_evict_vram: 0 MiB evicted (purged=%llu MiB/%u bos)",
                     (unsigned long long)(s3PurgedBytes >> 20), s3PurgedBos);
        }
        freeRanges();
        return kIOReturnSuccess;
    }

    S3EvictChunk *localEvict = static_cast<S3EvictChunk *>(
        IOMalloc(static_cast<size_t>(totalChunks) * sizeof(S3EvictChunk)));
    if (!localEvict) {
        freeRanges();
        return kIOReturnNoMemory;
    }
    bzero(localEvict, static_cast<size_t>(totalChunks) * sizeof(S3EvictChunk));
    uint32_t localCount = 0u;
    uint64_t localBytes = 0ull;
    uint64_t stageMc = 0ull;
    uint64_t dccVramGartMc = 0ull;
    uint64_t sdmaBytes = 0ull;
    uint64_t dccBytes = 0ull;
    uint64_t bar0Bytes = 0ull;
    uint32_t sdmaChunks = 0u;
    uint32_t dccChunks = 0u;
    uint32_t bar0Chunks = 0u;
    const uint64_t evictStartNs = n1c_now_ns();

    // Flush CPU BAR0 WC writes to VRAM before SDMA7 reads VRAM, and invalidate
    // HDP read cache so any BAR0 CPU fallback reads see prior GPU writes.
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
    amdgpu_hdp_invalidate(*ctx.dev);

    auto evictRange = [&](uint64_t mc, uint64_t bytes, bool isHi,
                          bool isDcc, uint8_t dccMaxBlock) -> IOReturn {
        uint64_t off = 0ull;
        while (off < bytes) {
            if (localCount >= totalChunks) return kIOReturnNoResources;
            const uint64_t chunkLen = garnets3::eviction_chunk_len(bytes, off);
            IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, kIODirectionInOut | kIOMemoryMapperNone,
                static_cast<vm_size_t>(chunkLen), PAGE_SIZE);
            if (!md) return kIOReturnNoMemory;
            if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                md->release();
                return kIOReturnNoMemory;
            }
            const uint64_t vramOff = (mc + off) - ctx.gmc.vram_start;
            void *dstCpu = md->getBytesNoCopy();
            const bool bar0Vis = !isHi && (dstCpu != nullptr) &&
                                 bar0_range_ok(*ctx.dev, vramOff, chunkLen);
            const bool pageAligned = (chunkLen & (kPage - 1ull)) == 0ull;
            const auto mode = garnets3::select_s3_vram_copy_mode(
                chunkLen, bar0Vis, sdma_ready_for_s3(ctx), pageAligned, isDcc);
            if (mode == garnets3::S3VramCopyMode::Unavailable) {
                md->complete(kIODirectionInOut);
                md->release();
                return kIOReturnNotReady;
            }
            if (mode == garnets3::S3VramCopyMode::SdmaDma) {
                const IOReturn sc = s3_sdma_transfer_chunk(
                    ctx, md, mc + off, chunkLen, stageMc, dccVramGartMc,
                    /*vramToSys=*/true, isDcc, dccMaxBlock);
                if (sc == kIOReturnSuccess) {
                    sdmaBytes += chunkLen;
                    ++sdmaChunks;
                    if (isDcc) {
                        dccBytes += chunkLen;
                        ++dccChunks;
                    }
                } else if (garnets3::s3_sdma_fallback_allowed(
                               bar0Vis, sc == kIOReturnTimeout,
                               ctx.sdma.instance[0].unresolved_fence, n1c_hung(), isDcc)) {
                    s3_bar0_read_vram(*ctx.dev, vramOff, dstCpu, chunkLen);
                    bar0Bytes += chunkLen;
                    ++bar0Chunks;
                } else {
                    md->complete(kIODirectionInOut);
                    md->release();
                    return sc;
                }
            } else {
                s3_bar0_read_vram(*ctx.dev, vramOff, dstCpu, chunkLen);
                bar0Bytes += chunkLen;
                ++bar0Chunks;
            }
            localEvict[localCount++] = S3EvictChunk{ md, mc + off, chunkLen, isHi, isDcc, dccMaxBlock };
            localBytes += chunkLen;
            off += chunkLen;
        }
        return kIOReturnSuccess;
    };

    IOReturn evRc = kIOReturnSuccess;
    for (uint32_t i = 0u; evRc == kIOReturnSuccess && i < rangeCount; ++i) {
        evRc = evictRange(ranges[i].mc, ranges[i].size, ranges[i].hi,
                          ranges[i].dcc, ranges[i].dccMaxBlock);
    }
    freeRanges();
    if (evRc != kIOReturnSuccess) {
        freeChunkArray(localEvict, localCount, totalChunks);
        return evRc;
    }

    const uint64_t evictMs = (n1c_now_ns() - evictStartNs) / 1000000ull;
    RDNA4LOG("n1c_s3_evict_vram: %llu MiB in %llu ms (sdma=%llu MiB/%u chunks, dcc=%llu MiB/%u chunks, bar0=%llu KiB/%u chunks, purged=%llu MiB/%u bos)",
             (unsigned long long)(localBytes >> 20), (unsigned long long)evictMs,
             (unsigned long long)(sdmaBytes >> 20), sdmaChunks,
             (unsigned long long)(dccBytes >> 20), dccChunks,
             (unsigned long long)(bar0Bytes >> 10), bar0Chunks,
             (unsigned long long)(s3PurgedBytes >> 20), s3PurgedBos);

    {
        ScopedLock vp(gVramPoolLock);
        gS3Evict      = localEvict;
        gS3EvictCap   = totalChunks;
        gS3EvictCount = localCount;
        gS3EvictBytes = localBytes;
    }
    if (outBytes) *outBytes = localBytes;
    if (outChunks) *outChunks = localCount;
    return kIOReturnSuccess;
}

IOReturn n1c_s3_restore_vram(BringupContext &ctx, uint64_t *outBytes) {
    if (outBytes) *outBytes = 0ull;
    if (!ctx.dev) return kIOReturnNotReady;
    if (!n1c_ensure_locks()) return kIOReturnNoMemory;

    S3EvictChunk *localEvict = nullptr;
    uint32_t localCap = 0u;
    uint32_t localCount = 0u;
    {
        ScopedLock vp(gVramPoolLock);
        localEvict    = gS3Evict;
        localCap      = gS3EvictCap;
        localCount    = gS3EvictCount;
        gS3Evict      = nullptr;
        gS3EvictCap   = 0u;
        gS3EvictCount = 0u;
        gS3EvictBytes = 0ull;
    }

    auto freeChunkArray = [](S3EvictChunk *arr, uint32_t count, uint32_t cap) {
        if (!arr) return;
        for (uint32_t i = 0u; i < count; ++i) {
            if (arr[i].md) {
                arr[i].md->complete(kIODirectionInOut);
                arr[i].md->release();
                arr[i].md = nullptr;
            }
        }
        if (cap != 0u) {
            IOFree(arr, static_cast<size_t>(cap) * sizeof(S3EvictChunk));
        }
    };

    if (!localEvict || localCount == 0u) {
        freeChunkArray(localEvict, localCount, localCap);
        return kIOReturnSuccess;
    }

    uint64_t stageMc = 0ull;
    uint64_t dccVramGartMc = 0ull;
    uint64_t restored = 0ull;
    uint64_t sdmaBytes = 0ull;
    uint64_t dccBytes = 0ull;
    uint64_t bar0Bytes = 0ull;
    uint32_t sdmaChunks = 0u;
    uint32_t dccChunks = 0u;
    uint32_t bar0Chunks = 0u;
    const uint64_t restoreStartNs = n1c_now_ns();
    IOReturn resRc = kIOReturnSuccess;
    for (uint32_t i = 0u; i < localCount; ++i) {
        const auto &c = localEvict[i];
        if (!c.md || c.size == 0ull) continue;
        const uint64_t vramOff = c.mc - ctx.gmc.vram_start;
        const void *srcCpu = c.md->getBytesNoCopy();
        const bool bar0Vis = !c.hi && (srcCpu != nullptr) &&
                             bar0_range_ok(*ctx.dev, vramOff, c.size);
        const bool pageAligned = (c.size & (kPage - 1ull)) == 0ull;
        const auto mode = garnets3::select_s3_vram_copy_mode(
            c.size, bar0Vis, sdma_ready_for_s3(ctx), pageAligned, c.dcc);
        if (mode == garnets3::S3VramCopyMode::Unavailable) {
            resRc = kIOReturnNotReady;
            break;
        }
        if (mode == garnets3::S3VramCopyMode::SdmaDma) {
            const IOReturn sc = s3_sdma_transfer_chunk(
                ctx, c.md, c.mc, c.size, stageMc, dccVramGartMc,
                /*vramToSys=*/false, c.dcc, c.dccMaxBlock);
            if (sc == kIOReturnSuccess) {
                sdmaBytes += c.size;
                ++sdmaChunks;
                if (c.dcc) {
                    dccBytes += c.size;
                    ++dccChunks;
                }
            } else if (garnets3::s3_sdma_fallback_allowed(
                           bar0Vis, sc == kIOReturnTimeout,
                           ctx.sdma.instance[0].unresolved_fence, n1c_hung(), c.dcc)) {
                bar0_memcpy_to_vram(*ctx.dev, vramOff, srcCpu, c.size);
                bar0Bytes += c.size;
                ++bar0Chunks;
            } else {
                resRc = sc;
                break;
            }
        } else {
            bar0_memcpy_to_vram(*ctx.dev, vramOff, srcCpu, c.size);
            bar0Bytes += c.size;
            ++bar0Chunks;
        }
        restored += c.size;
        if (!c.hi && srcCpu != nullptr && c.size == kArenaBlockBytes && c.mc >= ctx.gmc.vram_start) {
            ScopedLock vp(gVramPoolLock);
            if (PtShadowPool *sh = pt_shadow_active()) {
                const uint64_t pa = ctx.gmc.vram_base_offset + (c.mc - ctx.gmc.vram_start);
                (void)sh->sync_block_from_host(pa, srcCpu, c.size);
            }
        }
    }
    if (resRc == kIOReturnSuccess) {
        storeFence();
        (void)gmc_hdp_flush(*ctx.dev);
        amdgpu_hdp_invalidate(*ctx.dev);
        const uint64_t restoreMs = (n1c_now_ns() - restoreStartNs) / 1000000ull;
        RDNA4LOG("n1c_s3_restore_vram: %llu MiB in %llu ms (sdma=%llu MiB/%u chunks, dcc=%llu MiB/%u chunks, bar0=%llu KiB/%u chunks)",
                 (unsigned long long)(restored >> 20), (unsigned long long)restoreMs,
                 (unsigned long long)(sdmaBytes >> 20), sdmaChunks,
                 (unsigned long long)(dccBytes >> 20), dccChunks,
                 (unsigned long long)(bar0Bytes >> 10), bar0Chunks);
    }
    freeChunkArray(localEvict, localCount, localCap);
    if (resRc != kIOReturnSuccess) {
        return resRc;
    }
    if (outBytes) *outBytes = restored;
    return kIOReturnSuccess;
}

namespace ioaccel_res {

IOReturn ioaccel_res_describe_allocations(
    GarnetPidAllocEntry *outEntries,
    uint32_t maxEntries,
    uint32_t *outCount,
    uint64_t *outDriverVramBytes,
    uint64_t *outDriverGttBytes,
    GarnetDriverAllocSummary *outSummary) {
    if (outCount) *outCount = 0u;
    if (outDriverVramBytes) *outDriverVramBytes = 0ull;
    if (outDriverGttBytes) *outDriverGttBytes = 0ull;
    if (outSummary) *outSummary = GarnetDriverAllocSummary {};
    if (maxEntries > 0u && !outEntries) return kIOReturnBadArgument;

    garnet_ioaccel::DriverAllocAccumulator acc {};
    acc.init(outEntries, maxEntries);

    if (gSessionTableLock) {
        constexpr size_t kSlotsBytes = static_cast<size_t>(kMaxSessions) * sizeof(Session *);
        auto **slots = static_cast<Session **>(IOMalloc(kSlotsBytes));
        if (!slots) return kIOReturnNoMemory;
        bzero(slots, kSlotsBytes);
        {
            ScopedLock tbl(gSessionTableLock);
            for (uint32_t i = 0u; i < kMaxSessions; ++i) {
                slots[i] = gSlot[i];
            }
        }
        for (uint32_t i = 0u; i < kMaxSessions; ++i) {
            Session *s = slots[i];
            if (!s || !s->lock) continue;
            ScopedLock sl(s->lock);
            if (!s->open || !s->boUsed || !s->bo) continue;
            if (s->bufIbVram.size != 0ull) {
                acc.add_session_bo(s->ownerPid, s->bufIbVram.size,
                                   /*isVram=*/true, /*isGtt=*/false, /*hasSharedAlias=*/false);
            }
            for (uint32_t h = 1u; h < RDNA4N_MAX_BOS; ++h) {
                if (!s->boUsed[h]) continue;
                const Bo &b = s->bo[h];
                const bool isVram = (b.kind == kBoVis || b.kind == kBoHi);
                const bool isGtt  = (b.kind == kBoGtt || b.kind == kBoHost);
                acc.add_session_bo(s->ownerPid, b.size, isVram, isGtt,
                                   b.sharedVramBo != nullptr);
            }
        }
        IOFree(slots, kSlotsBytes);
    }

    if (gVramPoolLock) {
        ScopedLock vp(gVramPoolLock);
        if (gParkRootVram.size != 0ull) {
            acc.add_driver_vram(gParkRootVram.size);
        }
        for (uint32_t i = 0u; i < gPtN; ++i) {
            if (gPt[i].size != 0ull) {
                acc.add_driver_vram(gPt[i].size);
            }
        }
        for (uint32_t i = 0u; i < gDeferredFreeCount; ++i) {
            if (gDeferredFrees[i].a.size != 0ull) {
                acc.add_driver_vram(gDeferredFrees[i].a.size);
            }
        }
    }

    collect_shared_allocations(&acc);

    if (outCount) *outCount = acc.summary.pidCount;
    if (outDriverVramBytes) *outDriverVramBytes = acc.summary.driverVramBytes;
    if (outDriverGttBytes) *outDriverGttBytes = acc.summary.driverGttBytes;
    if (outSummary) *outSummary = acc.summary;
    return kIOReturnSuccess;
}

} // namespace ioaccel_res

} // namespace amdgpu
