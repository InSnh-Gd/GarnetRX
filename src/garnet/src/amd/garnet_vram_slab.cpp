// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel runtime wiring for garnet::v030::VramSlabPoolT and LowVaAllocatorT.
// All large pool/tracker structures are heap-allocated via IOMalloc to keep
// every kernel stack frame strictly under 1536 bytes.

#include "garnet_vram_slab.hpp"
#include "garnet_vram_slab_bridge_pure.h"
#include "garnet_submit_pure.h"

#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <pexpert/pexpert.h>

#include "amdgpu_gmc.h"
#include "amdgpu_log.h"
#include "amdgpu_regs.h"
#include "garnet_telemetry.hpp"

namespace amdgpu {

struct VramSlabRuntime {
    vram_slab::KernelSlabPool *visPool     { nullptr };
    vram_slab::KernelSlabPool *hiPool      { nullptr };
    VRAMAllocation             visArena    {};
    VRAMAllocation             hiArena     {};
    uint64_t                   visBaseMc   { 0ull };
    uint8_t                   *visCpuBase  { nullptr };
    uint64_t                   visChunkSz  { 0ull };
    uint64_t                   hiChunkSz   { 0ull };
    uint64_t                   fallbackAllocs { 0ull };
    bool                       enabled     { false };
};

struct VramLowVaTracker {
    vram_slab::KernelLowVaTracker tracker {};
};

namespace {

volatile uint32_t gSlabBootLatch { 0u }; // 0 = unset, 1 = off, 2 = on

inline uint64_t runtime_total_slab_free(const VramSlabRuntime *rt) {
    if (!rt || !rt->enabled) return 0ull;
    uint64_t total = 0ull;
    if (rt->visPool && rt->visPool->isInitialized()) {
        total += vram_slab::compute_slab_free_bytes(
            rt->visPool->arenaBytes(), rt->visPool->allocatedBytesLive());
    }
    if (rt->hiPool && rt->hiPool->isInitialized()) {
        total += vram_slab::compute_slab_free_bytes(
            rt->hiPool->arenaBytes(), rt->hiPool->allocatedBytesLive());
    }
    return total;
}

bool init_one_pool(VRAMBumpAllocator &rangeAlloc, bool isSmallBarVis,
                   vram_slab::KernelSlabPool **outPool,
                   VRAMAllocation *outArena, uint64_t *outChunkSz) {
    *outPool    = nullptr;
    *outArena   = VRAMAllocation {};
    *outChunkSz = 0ull;
    if (!rangeAlloc.is_inited()) return false;

    const auto plan = vram_slab::plan_slab_arena(rangeAlloc.size(), isSmallBarVis);
    if (!plan.valid || plan.chunkBytes == 0ull || plan.chunkCount == 0u) {
        return false;
    }

    // Carve chunk-aligned arena; back off chunkCount if alignment trims tail.
    VRAMAllocation arena {};
    uint32_t chunks = plan.chunkCount;
    bool carved = false;
    while (chunks > 0u) {
        const uint64_t wantBytes = plan.chunkBytes * static_cast<uint64_t>(chunks);
        if (rangeAlloc.alloc(wantBytes, plan.chunkBytes, &arena)) {
            carved = true;
            break;
        }
        --chunks;
    }
    if (!carved || arena.size == 0ull) return false;

    auto *pool = static_cast<vram_slab::KernelSlabPool *>(
        IOMalloc(sizeof(vram_slab::KernelSlabPool)));
    if (!pool) {
        rangeAlloc.free(arena);
        return false;
    }
    bzero(pool, sizeof(vram_slab::KernelSlabPool));

    const auto st = pool->init(arena.gpu_va, arena.size, plan.chunkBytes);
    if (st != garnet::v030::AllocStatus::kOk) {
        IOFree(pool, sizeof(vram_slab::KernelSlabPool));
        rangeAlloc.free(arena);
        return false;
    }

    *outPool    = pool;
    *outArena   = arena;
    *outChunkSz = plan.chunkBytes;
    return true;
}

} // namespace

bool vram_align2m_on() {
    static uint32_t sLatch = 0u;
    uint32_t v = __atomic_load_n(&sLatch, __ATOMIC_ACQUIRE);
    if (v == 0u) {
        uint32_t arg = 1u;
        const bool off = PE_parse_boot_argn("garnet-align2m", &arg, sizeof(arg)) && arg == 0u;
        v = off ? 1u : 2u;
        __atomic_store_n(&sLatch, v, __ATOMIC_RELEASE);
    }
    return v == 2u;
}

bool vram_slab_boot_on() {
    uint32_t v = __atomic_load_n(&gSlabBootLatch, __ATOMIC_ACQUIRE);
    if (v == 0u) {
        uint32_t arg = 1u;
        const bool present = PE_parse_boot_argn("garnet-vram-slab", &arg, sizeof(arg));
        v = vram_slab::boot_enabled(present, arg) ? 2u : 1u;
        __atomic_store_n(&gSlabBootLatch, v, __ATOMIC_RELEASE);
    }
    return v == 2u;
}

void vram_slab_init(const DeviceContext &dev, GMCContext &gmc) {
    if (gmc.slab_state != nullptr) return;
    if (!vram_slab_boot_on()) {
        telemetry_v2_set_slab_free(0ull);
        GMC_LOG("vram_slab: disabled by boot-arg garnet-vram-slab=0 (range allocator active)");
        return;
    }

    auto *rt = static_cast<VramSlabRuntime *>(IOMalloc(sizeof(VramSlabRuntime)));
    if (!rt) {
        GMC_LOG("vram_slab: IOMalloc(VramSlabRuntime) failed — falling back to range allocator");
        return;
    }
    bzero(rt, sizeof(VramSlabRuntime));

    const bool isSmallBar = (gmc.visible_vram_size < gmc.real_vram_size) &&
                            (gmc.visible_vram_size <= (512ull << 20));
    const bool visOk = init_one_pool(gmc.vram_alloc, isSmallBar,
                                     &rt->visPool, &rt->visArena, &rt->visChunkSz);
    if (visOk) {
        rt->visBaseMc  = rt->visArena.gpu_va;
        rt->visCpuBase = static_cast<uint8_t *>(rt->visArena.cpu_ptr);
    }

    const bool hiOk = gmc.vram_alloc_hi.is_inited() &&
                      init_one_pool(gmc.vram_alloc_hi, false,
                                    &rt->hiPool, &rt->hiArena, &rt->hiChunkSz);

    if (!visOk && !hiOk) {
        IOFree(rt, sizeof(VramSlabRuntime));
        telemetry_v2_set_slab_free(0ull);
        GMC_LOG("vram_slab: pool too small for slab arena — falling back to range allocator");
        return;
    }

    rt->enabled    = true;
    gmc.slab_state = rt;
    telemetry_v2_set_slab_free(runtime_total_slab_free(rt));

    GMC_LOG("vram_slab: active (smallBar=%u vis=%llu MiB [%llu MiB chunks] hi=%llu MiB [%llu MiB chunks] bar0=%llu MiB)",
            isSmallBar ? 1u : 0u,
            (unsigned long long)(rt->visArena.size >> 20),
            (unsigned long long)(rt->visChunkSz >> 20),
            (unsigned long long)(rt->hiArena.size >> 20),
            (unsigned long long)(rt->hiChunkSz >> 20),
            (unsigned long long)(dev.bar0Size >> 20));
}

void vram_slab_destroy(GMCContext &gmc) {
    VramSlabRuntime *rt = gmc.slab_state;
    gmc.slab_state = nullptr;
    telemetry_v2_set_slab_free(0ull);
    if (!rt) return;

    if (rt->visPool) {
        if (rt->visPool->allocatedBytesLive() == 0ull && rt->visArena.size != 0ull &&
            gmc.vram_alloc.is_inited()) {
            gmc.vram_alloc.free(rt->visArena);
        }
        IOFree(rt->visPool, sizeof(vram_slab::KernelSlabPool));
        rt->visPool = nullptr;
    }
    if (rt->hiPool) {
        if (rt->hiPool->allocatedBytesLive() == 0ull && rt->hiArena.size != 0ull &&
            gmc.vram_alloc_hi.is_inited()) {
            gmc.vram_alloc_hi.free(rt->hiArena);
        }
        IOFree(rt->hiPool, sizeof(vram_slab::KernelSlabPool));
        rt->hiPool = nullptr;
    }
    IOFree(rt, sizeof(VramSlabRuntime));
}

bool vram_pool_alloc_locked(GMCContext &gmc, bool hi, uint64_t bytes, uint64_t align,
                            VRAMAllocation *out) {
    if (!out || bytes == 0ull) return false;
    *out = VRAMAllocation {};

    VramSlabRuntime *rt = gmc.slab_state;
    if (rt && rt->enabled) {
        vram_slab::KernelSlabPool *pool = hi ? rt->hiPool : rt->visPool;
        if (pool && pool->isInitialized()) {
            garnet::v030::SlabAllocation sa {};
            const auto st = pool->alloc(bytes, align, sa);
            if (st == garnet::v030::AllocStatus::kOk) {
                vram_slab::pack_slab_into_vram(
                    sa,
                    hi ? rt->hiArena.gpu_va : rt->visBaseMc,
                    hi ? nullptr : rt->visCpuBase,
                    hi, align, *out);
                telemetry_v2_set_slab_free(runtime_total_slab_free(rt));
                return true;
            }
            // kTooLarge (>chunkBytes / >64 MiB) or kOutOfMemory falls back to range allocator.
            ++rt->fallbackAllocs;
        }
    }

    VRAMBumpAllocator &rangeAlloc = hi ? gmc.vram_alloc_hi : gmc.vram_alloc;
    if (!rangeAlloc.is_inited()) return false;
    const uint64_t place = rdna4native::s1c::bo_place_align(bytes, align, rangeAlloc.bytes_free(), rangeAlloc.size(),
                                                    vram_align2m_on());
    return rangeAlloc.alloc_preferring(bytes, align, place, out);
}

void vram_pool_free_locked(GMCContext &gmc, bool hi, const VRAMAllocation &a) {
    if (a.size == 0ull) return;

    if (a.slab_valid != 0u) {
        VramSlabRuntime *rt = gmc.slab_state;
        const bool slabHi = (a.slab_hi != 0u);
        vram_slab::KernelSlabPool *pool =
            (rt && rt->enabled) ? (slabHi ? rt->hiPool : rt->visPool) : nullptr;
        if (!pool || !pool->isInitialized()) {
            GMC_LOG("vram_slab: free of slab allocation at mc=%#llx (%llu B) with inactive pool — quarantined",
                    (unsigned long long)a.gpu_va, (unsigned long long)a.size);
            return;
        }
        garnet::v030::SlabAllocation sa {};
        if (!vram_slab::unpack_vram_to_slab(a, sa)) return;
        const auto st = pool->free(sa);
        if (st != garnet::v030::AllocStatus::kOk) {
            GMC_LOG("vram_slab: ABA/invalid free rejected (%s, hi=%u, mc=%#llx, chunk=%u slot=%u gen=%u/%u)",
                    garnet::v030::alloc_status_name(st),
                    slabHi ? 1u : 0u,
                    (unsigned long long)a.gpu_va,
                    sa.chunkIdx, sa.slotIdx, sa.chunkGeneration, sa.slotGeneration);
            return;
        }
        telemetry_v2_set_slab_free(runtime_total_slab_free(rt));
        return;
    }

    VRAMBumpAllocator &rangeAlloc = hi ? gmc.vram_alloc_hi : gmc.vram_alloc;
    if (rangeAlloc.is_inited()) {
        rangeAlloc.free(a);
    }
}

uint64_t vram_slab_free_bytes_locked(const GMCContext &gmc, bool hi) {
    const VramSlabRuntime *rt = gmc.slab_state;
    if (!rt || !rt->enabled) return 0ull;
    const vram_slab::KernelSlabPool *pool = hi ? rt->hiPool : rt->visPool;
    if (!pool || !pool->isInitialized()) return 0ull;
    return vram_slab::compute_slab_free_bytes(pool->arenaBytes(), pool->allocatedBytesLive());
}

void vram_slab_publish_ioreg(IOService *owner, const GMCContext &gmc) {
    if (!owner) return;
    const VramSlabRuntime *rt = gmc.slab_state;
    const bool active = (rt != nullptr && rt->enabled);
    owner->setProperty("Garnet,VramSlabEnabled", active);
    owner->setProperty("Garnet,VramSlabBootEnabled", vram_slab_boot_on());
    if (!active) return;

    owner->setProperty("Garnet,VramSlabVisArenaBytes", rt->visArena.size, 64);
    owner->setProperty("Garnet,VramSlabVisChunkBytes", rt->visChunkSz, 64);
    owner->setProperty("Garnet,VramSlabHiArenaBytes", rt->hiArena.size, 64);
    owner->setProperty("Garnet,VramSlabHiChunkBytes", rt->hiChunkSz, 64);
    owner->setProperty("Garnet,VramSlabFreeBytes", runtime_total_slab_free(rt), 64);

    uint64_t dblFree = 0ull;
    if (rt->visPool) dblFree += rt->visPool->doubleFreeRejects();
    if (rt->hiPool)  dblFree += rt->hiPool->doubleFreeRejects();
    owner->setProperty("Garnet,VramSlabDoubleFreeRejects", dblFree, 64);

    // Heap-allocate SlabTelemetry scratch to keep stack frame strictly < 1536 B.
    auto *snap = static_cast<garnet::v030::SlabTelemetry *>(
        IOMalloc(sizeof(garnet::v030::SlabTelemetry)));
    if (snap) {
        if (rt->visPool && rt->visPool->isInitialized()) {
            rt->visPool->telemetryInto(*snap);
            owner->setProperty("Garnet,VramSlabVisFragBps", static_cast<uint64_t>(snap->internalFragBps), 32);
            owner->setProperty("Garnet,VramSlabVisSlackBps", static_cast<uint64_t>(snap->chunkSlackBps), 32);
        }
        if (rt->hiPool && rt->hiPool->isInitialized()) {
            rt->hiPool->telemetryInto(*snap);
            owner->setProperty("Garnet,VramSlabHiFragBps", static_cast<uint64_t>(snap->internalFragBps), 32);
            owner->setProperty("Garnet,VramSlabHiSlackBps", static_cast<uint64_t>(snap->chunkSlackBps), 32);
        }
        IOFree(snap, sizeof(garnet::v030::SlabTelemetry));
    }
}

VramLowVaTracker *vram_low_va_create() {
    if (!vram_slab_boot_on()) return nullptr;
    auto *t = static_cast<VramLowVaTracker *>(IOMalloc(sizeof(VramLowVaTracker)));
    if (!t) return nullptr;
    bzero(t, sizeof(VramLowVaTracker));
    if (t->tracker.init() != garnet::v030::AllocStatus::kOk) {
        IOFree(t, sizeof(VramLowVaTracker));
        return nullptr;
    }
    return t;
}

void vram_low_va_destroy(VramLowVaTracker *&tracker) {
    if (!tracker) return;
    IOFree(tracker, sizeof(VramLowVaTracker));
    tracker = nullptr;
}

void vram_low_va_reserve_fixed(VramLowVaTracker *&tracker, uint64_t va, uint64_t size) {
    if (!vram_slab_boot_on() || size == 0ull || va > (~0ull - size)) return;
    if (va < garnet::v030::kLowVaWindowBase ||
        (va + size) > garnet::v030::kLowVaWindowLimit) {
        return;
    }
    if (!tracker) {
        tracker = vram_low_va_create();
        if (!tracker) return;
    }
    garnet::v030::LowVaAllocation alloc {};
    (void)tracker->tracker.reserveFixed(va, size, alloc);
}

void vram_low_va_release_range(VramLowVaTracker *tracker, uint64_t va, uint64_t size) {
    if (!tracker || size == 0ull) return;
    (void)tracker->tracker.releaseRange(va, size);
}

bool vram_low_va_alloc(VramLowVaTracker *&tracker, uint64_t size, uint64_t align, uint64_t *outVa) {
    if (!outVa || !vram_slab_boot_on()) return false;
    *outVa = 0ull;
    if (!tracker) {
        tracker = vram_low_va_create();
        if (!tracker) return false;
    }
    garnet::v030::LowVaAllocation alloc {};
    if (tracker->tracker.alloc(size, align, alloc) != garnet::v030::AllocStatus::kOk) {
        return false;
    }
    *outVa = alloc.va;
    return true;
}

} // namespace amdgpu
