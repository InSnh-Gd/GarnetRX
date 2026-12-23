// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_buffer_ops.cpp: Bounded RDNA4N_SEL_BUFFER_COPY/FILL via protected
// kernel IB page (kBufferIbVa), SDMA0/GFX-PT high-VRAM zeroing, and async
// GL2 invalidation for DCC->non-DCC VRAM reuse.

#include "garnet_submit_internal.hpp"
#include "garnet_trace_ring.hpp"
#include "garnet_trace_ring_pure.h"

namespace amdgpu {

namespace {

// Allocate and map the session's protected 4 KiB buffer-op IB page at kBufferIbVa (0x1000).
IOReturn ensure_buffer_ib_locked(Session *s) {
    if (!s || !gCtx || !gCtx->dev || s->rootPa == 0ull) return kIOReturnNotReady;
    if (s->bufIbVram.size != 0ull) return kIOReturnSuccess;

    VRAMAllocation a {};
    {
        ScopedLock vp(gVramPoolLock);
        if (!gCtx->gmc.vram_alloc.alloc(kPage, kPage, &a)) return kIOReturnNoMemory;
        const uint64_t off = a.gpu_va - gCtx->gmc.vram_start;
        if (!bar0_range_ok(*gCtx->dev, off, kPage)) {
            gCtx->gmc.vram_alloc.free(a);
            return kIOReturnNoSpace;
        }
        bar0_memset_vram(*gCtx->dev, off, 0u, kPage);
        storeFence();
        telemetry_v2_sync_vram(gCtx);
    }

    uint32_t ptRc = kOk;
    PtMem mem{ s };
    {
        ScopedLock vp(gVramPoolLock);
        const PtSnap snap = mem.snapshot();
        const uint64_t lf = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_EXECUTABLE, true, false, false);
        ptRc = pt_map(s->rootPa, kBufferIbVa, 1ull, pa_of_mc(a.gpu_va), lf, mem, false);
        if (ptRc != kOk) {
            pt_unmap(s->rootPa, kBufferIbVa, 1ull, mem);
            mem.rollback(snap, s->rootPa, kBufferIbVa, 1ull);
            mem.hold_rollback();
            gCtx->gmc.vram_alloc.free(a);
            telemetry_v2_sync_vram(gCtx);
        }
        storeFence();
    }
    if (ptRc != kOk) {
        session_settle_rollback(s, mem);
        return static_cast<IOReturn>(ptRc);
    }

    s->bufIbVram = a;
    (void)session_flush_if_bound(s);
    return kIOReturnSuccess;
}

} // namespace

IOReturn n1c_buffer_op(const N1cRef &ref, const rdna4n_buffer_op *in, bool fill, uint64_t *seqOut) {
    if (!in || !seqOut) return kIOReturnBadArgument;
    *seqOut = 0ull;

    ScopedPmAccess pm;
    if (!pm.entered) return pm.status;

    Session *s = session_acquire(ref);
    if (!s) return kIOReturnNotOpen;

    struct BufferEnv {
        Session *s;

        uint32_t gate() const {
            return static_cast<uint32_t>(gpu_gate(s));
        }

        BufferBo bo(uint32_t h) const {
            if (h == 0u || h >= RDNA4N_MAX_BOS || !s->boUsed[h]) {
                return BufferBo{ 0ull, false, false };
            }
            const Bo &b = s->bo[h];
            return BufferBo{ b.size, true, b.kind == kBoHost };
        }

        const VaEnt *maps() const { return s->maps; }
        uint32_t map_count() const { return s->vaHighWater; }

        uint32_t idle() {
            const BufferFlight fl { s->bufIbFlightSeq, s->bufIbFlightId };
            if (buffer_reset_loses(fl, s->id, gfx_seq_read())) {
                uint64_t retired = 0ull;
                const IOReturn wrc = wait_gfx_seq(fl.seq, kWaitCapNs, &retired);
                if (wrc != kIOReturnSuccess) return static_cast<uint32_t>(wrc);
            }
            return kOk;
        }

        uint32_t prepare() {
            return static_cast<uint32_t>(ensure_buffer_ib_locked(s));
        }

        uint32_t submit(const uint32_t *packet, uint32_t dwords, uint64_t *seqOut) {
            if (!gCtx || !gCtx->dev || s->bufIbVram.size == 0ull) return kNotReady;
            const uint64_t off = s->bufIbVram.gpu_va - gCtx->gmc.vram_start;
            const uint64_t bytes = static_cast<uint64_t>(dwords) * sizeof(uint32_t);
            if (bytes > kPage || !bar0_range_ok(*gCtx->dev, off, bytes)) return kBadArg;
            bar0_memcpy_to_vram(*gCtx->dev, off, packet, bytes);
            storeFence();
            (void)gmc_hdp_flush(*gCtx->dev);

            uint32_t vmid = 0u;
            const IOReturn brc = vmid_bind_for_submit(s, &vmid);
            if (brc != kIOReturnSuccess) return static_cast<uint32_t>(brc);

            const uint64_t ibVa = kBufferIbVa;
            const uint32_t ibBytes = static_cast<uint32_t>(bytes);
            uint64_t seq = 0ull;
            const IOReturn src = ring_submit(s, vmid, &ibVa, &ibBytes, 1u, false, 0ull, &seq);
            vmid_end_submit(s, vmid);
            if (src != kIOReturnSuccess) return static_cast<uint32_t>(src);

            s->bufIbFlightSeq = seq;
            s->bufIbFlightId  = s->id;
            *seqOut = seq;
            return kOk;
        }
    } env { s };

    uint64_t seq = 0ull;
    const uint32_t rc = buffer_run(env, *in, fill, &seq);
    IOLockUnlock(s->lock);
    if (rc == kOk) {
        smu_idle_dpm_note_activity(/*canBlock=*/false, /*heavy=*/true);
        *seqOut = seq;
    }
    return static_cast<IOReturn>(rc);
}

// Zero a VRAM range via SDMA0 CONSTANT_FILL (or BAR0 fallback when visible).
// Serialized under gSdmaLock so concurrent BO clears, S3 copies, and bartest
// never race on sdma.instance[0].wptr or kSDMAWBFenceOffset.
void n1c_sdma_lock() {
    n1c_ensure_locks();
    if (gSdmaLock) IOLockLock(gSdmaLock);
}

void n1c_sdma_unlock() {
    if (gSdmaLock) IOLockUnlock(gSdmaLock);
}

IOReturn n1c_sdma_copy_locked(BringupContext &ctx, uint64_t srcMc, uint64_t dstMc,
                              uint32_t bytes, uint64_t timeoutUs) {
    if (!ctx.dev || !ctx.sdma.instance[0].enabled || bytes == 0u) return kIOReturnNotReady;
    n1c_ensure_locks();
    ScopedGfxOffGuard gfxGuard(*ctx.dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    ScopedLock sl(gSdmaLock);
    return sdma_copy_linear_test(*ctx.dev, ctx.sdma.instance[0], srcMc, dstMc, bytes, timeoutUs);
}

IOReturn n1c_sdma_copy_batch_locked(BringupContext &ctx, const SDMALinearCopyOp *ops,
                                    uint32_t count, uint64_t timeoutUs) {
    if (!ctx.dev || !ctx.sdma.instance[0].enabled || !ops || count == 0u) return kIOReturnNotReady;
    n1c_ensure_locks();
    ScopedGfxOffGuard gfxGuard(*ctx.dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    ScopedLock sl(gSdmaLock);
    return sdma_copy_linear_batch(*ctx.dev, ctx.sdma.instance[0], ops, count, timeoutUs);
}

IOReturn n1c_sdma_copy_tiled_locked(BringupContext &ctx, const SDMATiledSubWindowOp &op,
                                    uint64_t timeoutUs) {
    if (!ctx.dev || !ctx.sdma.instance[0].enabled) return kIOReturnNotReady;
    n1c_ensure_locks();
    ScopedGfxOffGuard gfxGuard(*ctx.dev);
    if (!gfxGuard.ok()) return gfxGuard.status();
    ScopedLock sl(gSdmaLock);
    return sdma_copy_tiled_sub_window(*ctx.dev, ctx.sdma.instance[0], op, timeoutUs);
}

namespace {

// Kernel-owned pre-zeroed 1 MiB visible VRAM source for SDMA0 COPY_LINEAR zeroing
// of non-DCC hi-pool BOs (GFX12 SDMA_OP_CONST_FILL is avoided; COPY_LINEAR is verified).
constexpr uint64_t kZeroSrcBytes = 1ull << 20;
VRAMAllocation     gZeroSrc      {};
bool               gZeroSrcHave  { false };

bool ensure_zero_src(uint64_t *mcOut, uint64_t *sizeOut) {
    if (!gCtx || !gCtx->dev || !mcOut || !sizeOut) return false;
    ScopedLock vp(gVramPoolLock);
    if (!gZeroSrcHave) {
        VRAMAllocation a {};
        if (gCtx->gmc.vram_alloc.is_inited() &&
            gCtx->gmc.vram_alloc.alloc(kZeroSrcBytes, 65536ull, &a)) {
            const uint64_t off = a.gpu_va - gCtx->gmc.vram_start;
            if (bar0_range_ok(*gCtx->dev, off, a.size)) {
                bar0_memset_vram(*gCtx->dev, off, 0u, a.size);
                storeFence();
                (void)gmc_hdp_flush(*gCtx->dev);
                gZeroSrc = a;
                gZeroSrcHave = true;
                telemetry_v2_sync_vram(gCtx);
            } else {
                gCtx->gmc.vram_alloc.free(a);
            }
        }
    }
    if (!gZeroSrcHave) return false;
    *mcOut = gZeroSrc.gpu_va;
    *sizeOut = gZeroSrc.size;
    return true;
}

} // namespace

void n1c_s3_rezero_sdma_src(BringupContext &ctx) {
    if (!gZeroSrcHave || !ctx.dev || gZeroSrc.size == 0ull) return;
    const uint64_t off = gZeroSrc.gpu_va - ctx.gmc.vram_start;
    if (!bar0_range_ok(*ctx.dev, off, gZeroSrc.size)) return;
    bar0_memset_vram(*ctx.dev, off, 0u, gZeroSrc.size);
    storeFence();
    (void)gmc_hdp_flush(*ctx.dev);
}

IOReturn bo_zero_sdma_unlocked(uint64_t mc, uint64_t bytes) {
    if (!gCtx || !gCtx->dev || bytes == 0ull) return kIOReturnNotReady;
    const uint64_t vramOff = mc - gCtx->gmc.vram_start;
    const bool bar0Ok = bar0_range_ok(*gCtx->dev, vramOff, bytes);

    const auto &sdma = gCtx->sdma.instance[0];
    const bool sdmaReady = sdma.inited && sdma.enabled && !sdma.dma_unconfirmed &&
                           sdma.wb_cpu != nullptr && !n1c_hung();

    // For >= 64 KiB BOs when SDMA is ready, use batched SDMA COPY_LINEAR from the 1 MiB
    // pre-zeroed VRAM source instead of uncached PCIe BAR0 CPU memset loops (~50 us vs ms).
    if (sdmaReady && (!bar0Ok || bytes >= 65536ull)) {
        uint64_t srcMc = 0ull, srcSize = 0ull;
        if (ensure_zero_src(&srcMc, &srcSize) && srcSize != 0ull) {
            if (srcSize > kSDMACopyLinearMaxBytes) srcSize = kSDMACopyLinearMaxBytes;
            SDMALinearCopyOp ops[32] {};
            uint32_t nOps = 0u;
            uint64_t off = 0ull;
            IOReturn kr = kIOReturnSuccess;
            while (off < bytes) {
                const uint64_t rem = bytes - off;
                const uint32_t chunk = static_cast<uint32_t>(rem > srcSize ? srcSize : rem);
                ops[nOps++] = SDMALinearCopyOp{ srcMc, mc + off, chunk };
                off += chunk;
                if (nOps == 32u || off == bytes) {
                    kr = n1c_sdma_copy_batch_locked(*gCtx, ops, nOps, 2000000ull);
                    if (kr != kIOReturnSuccess) break;
                    nOps = 0u;
                }
            }
            if (kr == kIOReturnSuccess) {
                return kIOReturnSuccess;
            }
            // Never race a stalled/unconfirmed SDMA write with BAR0 CPU memset or mask
            // the timeout from caller quarantine logic on Full-BAR visible VRAM.
            if (kr == kIOReturnTimeout || gCtx->sdma.instance[0].unresolved_fence) {
                return (kr == kIOReturnTimeout) ? kr : kIOReturnTimeout;
            }
            if (!bar0Ok) return kr;
        } else if (!bar0Ok) {
            return kIOReturnNoMemory;
        }
    }

    if (bar0Ok) {
        bar0_memset_vram(*gCtx->dev, vramOff, 0u, bytes);
        storeFence();
        (void)gmc_hdp_flush(*gCtx->dev);
        return kIOReturnSuccess;
    }
    return kIOReturnNotReady;
}

namespace {

constexpr uint64_t  kClearDstBase  = 0x40000000ull; // 1 GiB (2 MiB aligned, separate PDB1 from kBufferIbVa)
constexpr uintptr_t kClearOwnerTag = 0x434C525054ULL;

Session        gClearSess   {};
VRAMAllocation gClearIbVram {};
uint32_t      *gClearIbCpu  { nullptr };
bool           gClearInited { false };

IOReturn ensure_clear_pt_locked() {
    if (gClearInited && gClearSess.rootPa != 0ull && gClearIbVram.size == kClearIbBytes && gClearIbCpu != nullptr) {
        return kIOReturnSuccess;
    }
    if (!gCtx || !gCtx->dev || !gCtx->cp.inited) return kIOReturnNotReady;

    if (!gClearIbCpu) {
        gClearIbCpu = static_cast<uint32_t *>(IOMalloc(kClearIbBytes));
        if (!gClearIbCpu) return kIOReturnNoMemory;
    }

    if (gClearIbVram.size == 0ull) {
        VRAMAllocation a {};
        ScopedLock vp(gVramPoolLock);
        if (!gCtx->gmc.vram_alloc.alloc(kClearIbBytes, kPage, &a)) return kIOReturnNoMemory;
        const uint64_t off = a.gpu_va - gCtx->gmc.vram_start;
        if (!bar0_range_ok(*gCtx->dev, off, kClearIbBytes)) {
            gCtx->gmc.vram_alloc.free(a);
            return kIOReturnNoSpace;
        }
        bar0_memset_vram(*gCtx->dev, off, 0u, kClearIbBytes);
        storeFence();
        gClearIbVram = a;
        telemetry_v2_sync_vram(gCtx);
    }

    if (gClearSess.rootPa == 0ull) {
        gClearSess.pagesInBlk = 4u;
        gClearSess.tlbSeq = 1ull;
        ScopedLock vp(gVramPoolLock);
        PtMem mem{ &gClearSess };
        const uint64_t root = mem.alloc_page();
        if (root == 0ull) return kIOReturnNoMemory;
        const uint64_t ibLf = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_EXECUTABLE,
                                         true, false, false);
        const uint32_t ibPages = kClearIbBytes >> kPageShift;
        const uint32_t prc = pt_map(root, kBufferIbVa, ibPages, pa_of_mc(gClearIbVram.gpu_va), ibLf, mem, false);
        if (prc != kOk) {
            pt_unmap(root, kBufferIbVa, ibPages, mem);
            return static_cast<IOReturn>(prc);
        }
        storeFence();
        gClearSess.rootPa = root;
    }

    gClearInited = true;
    return kIOReturnSuccess;
}

// The clear job may still be queued, so its command buffer and page table must stay as they
// are. Leak them and let the next clear build new ones.
void abandon_clear_pt_locked() {
    gClearInited          = false;
    gClearIbVram          = VRAMAllocation {};
    gClearSess.rootPa     = 0ull;
    gClearSess.nblk       = 0u;
    gClearSess.ptPages    = 0u;
    AMDGPU_LOG("native", "clear job unconfirmed: page table and command buffer retained");
}

IOReturn grab_clear_vmid(uint32_t *outVmid) {
    if (!outVmid) return kIOReturnBadArgument;
    *outVmid = 0u;
    const uint64_t drainDeadlineNs = n1c_busy_drain_deadline();
    for (uint32_t attempt = 0u; attempt < 4u; ++attempt) {
        rdna4vmid::Grant grant {};
        rdna4vmid::Result gr = rdna4vmid::Result::Busy;
        {
            ScopedGfxOffGuard gfxGuard(*gCtx->dev);
            if (!gfxGuard.ok()) return gfxGuard.status();
            ScopedLock vl(gVmidLock);
            gr = gVmidPool.grab(kClearOwnerTag, gClearSess.rootPa, ++gClearSess.tlbSeq, grant);
            if (gr == rdna4vmid::Result::Ok) {
                const IOReturn prc = ctx_prepare_vmid_locked(grant.vmid, gClearSess.rootPa);
                if (prc != kIOReturnSuccess) {
                    (void)gVmidPool.quarantine(kClearOwnerTag, grant.vmid);
                    return prc;
                }
                const IOReturn frc = flush_vmid_locked(grant.vmid);
                if (frc != kIOReturnSuccess) {
                    (void)gVmidPool.quarantine(kClearOwnerTag, grant.vmid);
                    return frc;
                }
                (void)gVmidPool.flushComplete(kClearOwnerTag, grant.vmid, grant.flushSeq);
                // Pin VMID under gVmidLock for the entire multi-chunk clear loop so no
                // concurrent session can steal it between 64 MiB chunks.
                gVmidPool.beginSubmit(grant.vmid);
                *outVmid = grant.vmid;
                return kIOReturnSuccess;
            }
        }
        if (gr != rdna4vmid::Result::Busy) return kIOReturnNoResources;
        // All pooled VMIDs busy: wait for current GFX submissions to retire and retry.
        const uint64_t target = __atomic_load_n(&gGfxEmitted, __ATOMIC_ACQUIRE);
        if (target > gfx_seq_read()) {
            const IOReturn wrc = ring_drain(false, target, drainDeadlineNs);
            if (wrc != kIOReturnSuccess) return wrc;
        } else {
            IOSleep(1);
        }
    }
    return kIOReturnBusy;
}

} // namespace

// Zero a VRAM allocation through a dedicated kernel clear-PT with CP_DMA
// zero-fill IB (buffer_build_zero_ib). When dcc=true, PTE.DCC=1 initializes
// GFX12 DCC compression metadata coherently; dcc=false serves as SDMA fallback.
IOReturn bo_zero_gfx_pt_unlocked(uint64_t mc, uint64_t bytes, bool dcc) {
    if (!gCtx || !gCtx->dev || !gCtx->cp.inited || bytes == 0ull) return kIOReturnNotReady;
    if (n1c_hung()) return kIOReturnAborted;
    if ((mc & (kPage - 1ull)) != 0ull || (bytes & (kPage - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }

    n1c_ensure_locks();
    ScopedLock cl(gClearPtLock);

    const IOReturn initRc = ensure_clear_pt_locked();
    if (initRc != kIOReturnSuccess) return initRc;

    const uint64_t clearLf = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE,
                                        /*sys=*/false, /*uc=*/false, dcc);
    const bool hugeOk = n1c_hugepage_on();
    const uint64_t ibVramOff = gClearIbVram.gpu_va - gCtx->gmc.vram_start;

    uint32_t vmid = 0u;
    IOReturn finalRc = kIOReturnSuccess;

    uint64_t off = 0ull;
    while (off < bytes) {
        const uint64_t rem = bytes - off;
        const uint64_t chunk = rem > kClearWindowBytes ? kClearWindowBytes : rem;
        const uint64_t chunkPages = chunk >> kPageShift;
        const uint64_t pa = pa_of_mc(mc + off);
        // Preserve lower 21 bits so interior 2 MiB blocks align for PDB0 huge-page leaves.
        const uint64_t dstVa = kClearDstBase + (pa & (kHuge2mBytes - 1ull));

        // 1. Map this <=64 MiB chunk into the clear PT.
        uint32_t mapRc = kOk;
        PtMem mapMem{ &gClearSess };
        {
            ScopedLock vp(gVramPoolLock);
            const PtSnap snap = mapMem.snapshot();
            mapRc = pt_map(gClearSess.rootPa, dstVa, chunkPages, pa, clearLf, mapMem, hugeOk);
            if (mapRc != kOk) {
                pt_unmap(gClearSess.rootPa, dstVa, chunkPages, mapMem);
                mapMem.rollback(snap, gClearSess.rootPa, dstVa, chunkPages);
                mapMem.hold_rollback();
            } else {
                storeFence();
            }
        }
        if (mapRc != kOk) {
            // Without a VMID nothing walks this root, and the next bind flushes.
            const bool flushed = (vmid == 0u) || (flush_vmid(vmid) == kIOReturnSuccess);
            {
                ScopedLock vp(gVramPoolLock);
                mapMem.finish_rollback(flushed);
            }
            finalRc = static_cast<IOReturn>(mapRc);
            break;
        }

        // 2. Build and upload the CP_DMA zero-fill IB into gClearIbVram.
        const uint32_t nDw = buffer_build_zero_ib(gClearIbCpu, kClearIbMaxDwords, dstVa, chunk);
        if (nDw == 0u || static_cast<uint64_t>(nDw) * 4ull > kClearIbBytes ||
            !bar0_range_ok(*gCtx->dev, ibVramOff, static_cast<uint64_t>(nDw) * 4ull)) {
            ScopedLock vp(gVramPoolLock);
            PtMem mem{ &gClearSess };
            pt_unmap(gClearSess.rootPa, dstVa, chunkPages, mem);
            storeFence();
            finalRc = kIOReturnBadArgument;
            break;
        }
        bar0_memcpy_to_vram(*gCtx->dev, ibVramOff, gClearIbCpu, static_cast<uint64_t>(nDw) * 4ull);
        storeFence();
        (void)gmc_hdp_flush(*gCtx->dev);

        // 3. Acquire/flush a pooled VMID for gClearSess and submit CP_DMA zero-fill IB.
        if (vmid == 0u) {
            finalRc = grab_clear_vmid(&vmid);
        } else {
            finalRc = flush_vmid(vmid);
        }
        if (finalRc != kIOReturnSuccess) {
            {
                ScopedLock vp(gVramPoolLock);
                PtMem mem{ &gClearSess };
                pt_unmap(gClearSess.rootPa, dstVa, chunkPages, mem);
                storeFence();
            }
            if (vmid != 0u) {
                ScopedLock vl(gVmidLock);
                gVmidPool.endSubmit(vmid);
                (void)gVmidPool.quarantine(kClearOwnerTag, vmid);
                vmid = 0u;
            }
            break;
        }

        uint64_t seq = 0ull;
        const IOReturn subRc = ring_submit_kernel(vmid, kBufferIbVa, nDw * 4u, &seq);
        IOReturn waitRc = subRc;
        if (subRc == kIOReturnSuccess) {
            waitRc = ring_drain(false, seq, n1c_busy_drain_deadline());
        }
        if (waitRc != kIOReturnSuccess) {
            // Quarantine VMID on submit/wait timeout so no future session reuses an in-flight VMID.
            if (subRc != kIOReturnSuccess) {
                ScopedLock vp(gVramPoolLock);
                PtMem mem{ &gClearSess };
                pt_unmap(gClearSess.rootPa, dstVa, chunkPages, mem);
                storeFence();
            } else {
                abandon_clear_pt_locked();
            }
            {
                ScopedLock vl(gVmidLock);
                gVmidPool.endSubmit(vmid);
                (void)gVmidPool.quarantine(kClearOwnerTag, vmid);
                vmid = 0u;
            }
            finalRc = waitRc;
            break;
        }

        // 4. Unmap the clear window and flush TLB before advancing.
        {
            ScopedLock vp(gVramPoolLock);
            PtMem mem{ &gClearSess };
            pt_unmap(gClearSess.rootPa, dstVa, chunkPages, mem);
            storeFence();
        }
        const IOReturn flRc = flush_vmid(vmid);
        if (flRc != kIOReturnSuccess) {
            ScopedLock vl(gVmidLock);
            gVmidPool.endSubmit(vmid);
            (void)gVmidPool.quarantine(kClearOwnerTag, vmid);
            vmid = 0u;
            finalRc = flRc;
            break;
        }
        off += chunk;
    }

    if (vmid != 0u) {
        ScopedGfxOffGuard gfxGuard(*gCtx->dev);
        ScopedLock vl(gVmidLock);
        const IOReturn parkRc = !gfxGuard.ok()
            ? gfxGuard.status()
            : ((gParkRootPa != 0ull) ? program_root_locked(vmid, gParkRootPa) : flush_vmid_locked(vmid));
        gVmidPool.endSubmit(vmid);
        if (parkRc == kIOReturnSuccess) {
            uint32_t released = 0u;
            (void)gVmidPool.forget(kClearOwnerTag, true, released);
        } else {
            (void)gVmidPool.quarantine(kClearOwnerTag, vmid);
            if (finalRc == kIOReturnSuccess) finalRc = parkRc;
        }
    }
    return finalRc;
}

// Emit an async ACQUIRE_MEM GL2 WB/INV followed by a trailing RELEASE_MEM seqno
// onto KGQ so ReBAR DCC->non-DCC VRAM recycling waits for GL2 completion.
IOReturn bo_gpu_gl2_inv_async(uint64_t *seqOut) {
    if (seqOut) *seqOut = 0ull;
    if (!gCtx || !gCtx->dev || !gCtx->cp.inited) return kIOReturnNotReady;
    if (n1c_hung()) return kIOReturnAborted;
    const uint64_t seqAddr = gCtx->cp.wb_bus + kWbOffsetNativeSeq;
    if ((seqAddr & 7ull) != 0ull) return kIOReturnBadArgument;

    uint32_t dw[32] {};
    uint64_t nextSeq = 0ull;
    {
        ScopedGfxOffGuard gfxGuard(*gCtx->dev);
        if (!gfxGuard.ok()) return gfxGuard.status();
        ScopedLock rl(gRingLock);
        const uint64_t retired = gfx_seq_read();
        const uint64_t prevEmitted = __atomic_load_n(&gGfxEmitted, __ATOMIC_RELAXED);
        nextSeq = prevEmitted + 1ull;
        uint32_t k = 0u;
        if (prevEmitted > retired) {
            const uint32_t pn = garnet_kgq_emit_pipeline_sync(dw + k, 32u - k, seqAddr, prevEmitted, retired);
            if (pn == 0u) return kIOReturnBadArgument;
            k += pn;
        }
        const uint32_t gn = buffer_build_gl2_inv(dw + k, 32u - k);
        if (gn != 8u) return kIOReturnBadArgument;
        k += gn;
        k += garnet_pm4_release_mem64(dw + k, seqAddr, nextSeq, false);

        const IOReturn prc = ring_put_locked(dw, k);
        if (prc != kIOReturnSuccess) return prc;

        const uint64_t kickNs = n1c_now_ns();
        rdna4native::g2::owner_note(gOwners, nextSeq, rdna4native::g2::kOwnerKernel, 0u, 0ull, 0u, kickNs);
        {
            ScopedLock hl(gHangLock);
            hang_kick(gHang, retired, nextSeq - 1ull, kickNs);
        }
        __atomic_store_n(&gGfxEmitted, nextSeq, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gGfxSubmitCount, 1ull, __ATOMIC_RELAXED);
    }
    trace_ring_emit(RDNA4N_TRACE_EV_GFX_SUBMIT, 0u, 0u, 0u, nextSeq, 0ull, 0ull,
                    trace_ring::kTraceFlagGfxGl2Inv);
    if (seqOut) *seqOut = nextSeq;
    return kIOReturnSuccess;
}

} // namespace amdgpu
