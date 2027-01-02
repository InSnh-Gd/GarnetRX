// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_submit_pure.h: Pure host-testable core of the Garnet native GPU
// submission engine — BO placement, GTT limits, GemVa validation, sorted VA
// interval index, 4-level GFX12 page-table mapper (with 2 MiB huge pages,
// PRT sparse leaves, and transactional rollback), command-submission parsing,
// KGQ/KCQ PM4 packet building, ring accounting, hang state machine, and waits.

#pragma once

#include <stdint.h>
#include <string.h>

#include "../GarnetNativeABI.h"
#include "amdgpu_pm4.h"
#include "cp_pm4_gfx12.h"
#include "garnet_gpuvm_shadow_pure.h"
#include "garnet_native_boot_pure.h"
#include "sq_trap_pure.h"

namespace rdna4native { namespace s1c {

// Raw IOReturn status constants (host-portable; verified against MacKernelSDK).
constexpr uint32_t kOk            = 0u;
constexpr uint32_t kNoMemory      = 0xe00002bdu;
constexpr uint32_t kNoResources   = 0xe00002beu;
constexpr uint32_t kNotPrivileged = 0xe00002c1u;
constexpr uint32_t kBadArg        = 0xe00002c2u;
constexpr uint32_t kExclusive     = 0xe00002c5u;
constexpr uint32_t kUnsupported   = 0xe00002c7u;
constexpr uint32_t kBusy          = 0xe00002d5u;
constexpr uint32_t kTimeout       = 0xe00002d6u;
constexpr uint32_t kNotReady      = 0xe00002d8u;
constexpr uint32_t kNotPermitted  = 0xe00002e2u;
constexpr uint32_t kAborted       = 0xe00002ebu;
constexpr uint32_t kNotFound      = 0xe00002f0u;

// Engine limits and geometry constants.
// Low kernel-reserved VA window [0x0000..0x3FFFF]: null guard (0x0000),
// buffer-op IB (0x1000), 4-slot VCN5 sealed IB staging arena (0x2000..0x39FFF),
// RO+X SQ trap handler TBA (0x3E000), and reserved kernel-private TMA ring (0x3F000).
constexpr uint64_t kVaFirst           = 0x40000ull;
static_assert(garnet_sq_trap::kSqTrapReserveEnd == kVaFirst,
              "2-page SQ trap TBA/TMA reservation must align cleanly with kVaFirst");
constexpr uint64_t kMaxBoBytes        = 32ull << 30;
constexpr uint64_t kMaxBoAlign        = 2ull << 20;

// Immutable "Garnet,MemoryCaps" (schema v1) snapshot derived from probed VRAM/BAR0
// for GarnetMetal.bundle lazy device queries (must match garnet_devcaps.h).
constexpr uint64_t kMemoryCapsVersion = 1ull;

struct MemoryCapsSnap {
    uint64_t version;
    uint64_t physical;
    uint64_t pool;
    uint64_t visible;
    uint64_t applicationBudget;
    uint64_t maxBuffer;
    uint64_t compositeMaxBuffer;
    bool     valid;
};

constexpr MemoryCapsSnap derive_memory_caps(uint64_t realVramBytes,
                                            uint64_t visPoolBytes,
                                            uint64_t hiPoolBytes,
                                            uint64_t visibleVramBytes,
                                            uint64_t appVramCapBytes) {
    MemoryCapsSnap out { kMemoryCapsVersion, 0ull, 0ull, 0ull, 0ull, 0ull, 0ull, false };
    if (realVramBytes == 0ull) return out;
    out.physical = realVramBytes;
    uint64_t pool = visPoolBytes + hiPoolBytes;
    if (pool == 0ull || pool > realVramBytes) pool = realVramBytes;
    out.pool = pool;

    uint64_t vis = (visPoolBytes != 0ull) ? visPoolBytes : visibleVramBytes;
    if (vis > pool) vis = pool;
    out.visible = vis;

    uint64_t appBudget = (appVramCapBytes != 0ull) ? appVramCapBytes : ((realVramBytes * 3ull) / 4ull);
    if (appBudget == 0ull || appBudget > pool) appBudget = pool;
    out.applicationBudget = appBudget;

    constexpr uint64_t kCompat4GiB = 4ull << 30;
    uint64_t maxBuf = (pool < kCompat4GiB) ? pool : kCompat4GiB;
    if (maxBuf > appBudget) maxBuf = appBudget;
    if (maxBuf == 0ull) maxBuf = pool;
    out.maxBuffer = maxBuf;

    uint64_t compMax = appBudget;
    if (compMax > kMaxBoBytes) compMax = kMaxBoBytes;
    if (compMax > pool)        compMax = pool;
    if (compMax < maxBuf)      compMax = maxBuf;
    out.compositeMaxBuffer = compMax;
    out.valid = (out.pool != 0ull && out.physical >= out.pool &&
                 out.visible <= out.pool && out.applicationBudget <= out.pool &&
                 out.maxBuffer != 0ull && out.maxBuffer <= out.pool &&
                 out.compositeMaxBuffer >= out.maxBuffer && out.compositeMaxBuffer <= out.pool);
    return out;
}
constexpr uint64_t kGttCapLegacy      = 512ull << 20;
constexpr uint64_t kGttMaxBoLegacy    = 64ull << 20;
constexpr uint64_t kGttCap            = kGttCapLegacy;
constexpr uint64_t kGttCapRoundUnit   = 1ull << 30;
constexpr uint64_t kGttCapMax         = 64ull << 30;
constexpr uint64_t kGttMaxBoMax       = 1ull << 30;
constexpr uint64_t kGttHostImportReserve = 256ull << 20;
constexpr uint64_t kPtCap             = 32ull << 20;
constexpr uint32_t kPtSpareMax        = 512u; // empty tables a session keeps for reuse
constexpr uint64_t kPtGlobalCapMax    = 64ull << 20;
constexpr uint32_t kMaxMaps           = 16384u;
constexpr uint64_t kHangNs               = 2000000000ull;
constexpr uint64_t kComputeHangDefaultMs = 30000ull;
constexpr uint64_t kComputeHangMinMs     = 2000ull;
constexpr uint64_t kComputeHangMaxMs     = 300000ull;
constexpr uint64_t kComputeHangNs        = kComputeHangDefaultMs * 1000000ull;
constexpr uint64_t kWaitCapNs            = RDNA4N_WAIT_CAP_NS;
constexpr uint32_t kRingSlackDwords   = 16u;
constexpr uint32_t kWbOffsetNativeSeq  = 0x0C0u;
constexpr uint32_t kWbOffsetComputeSeq = 0x0C8u;

enum HdpInvRing : uint32_t {
    kHdpRingGfx   = 0u,
    kHdpRingKcq   = 1u,
    kHdpRingSdma  = 2u,
    kHdpRingVcn   = 3u,
    kHdpRingCount = 4u,
};

// Deduplicates host-CPU NBIF 6.3.1 HDP 7.0 read-cache invalidation across IRQ handlers,
// RO seqno page publishers, and wait paths. Callers MUST invoke mark_invalidated*()
// strictly AFTER amdgpu_hdp_invalidate() finishes so concurrent waiters establish a
// release->acquire happens-before edge over the completed MMIO invalidation barrier.
struct HdpInvTracker {
    uint64_t covered[kHdpRingCount] {};

    void reset() {
        for (uint32_t i = 0u; i < kHdpRingCount; ++i) {
            __atomic_store_n(&covered[i], 0ull, __ATOMIC_RELEASE);
        }
    }

    bool needs_invalidate(uint32_t ring, uint64_t retired) const {
        if (ring >= kHdpRingCount || retired == 0ull) return false;
        return retired > __atomic_load_n(&covered[ring], __ATOMIC_ACQUIRE);
    }

    bool needs_invalidate_any(uint64_t gfxRet, uint64_t kcqRet,
                              uint64_t sdmaRet, uint64_t vcnRet) const {
        return needs_invalidate(kHdpRingGfx, gfxRet) ||
               needs_invalidate(kHdpRingKcq, kcqRet) ||
               needs_invalidate(kHdpRingSdma, sdmaRet) ||
               needs_invalidate(kHdpRingVcn, vcnRet);
    }

    void mark_invalidated(uint32_t ring, uint64_t retired) {
        if (ring >= kHdpRingCount || retired == 0ull) return;
        uint64_t cur = __atomic_load_n(&covered[ring], __ATOMIC_RELAXED);
        while (retired > cur) {
            if (__atomic_compare_exchange_n(&covered[ring], &cur, retired,
                                            /*weak=*/true, __ATOMIC_RELEASE,
                                            __ATOMIC_RELAXED)) {
                break;
            }
        }
    }

    void mark_invalidated_all(uint64_t gfxRet, uint64_t kcqRet,
                              uint64_t sdmaRet, uint64_t vcnRet) {
        mark_invalidated(kHdpRingGfx, gfxRet);
        mark_invalidated(kHdpRingKcq, kcqRet);
        mark_invalidated(kHdpRingSdma, sdmaRet);
        mark_invalidated(kHdpRingVcn, vcnRet);
    }
};
constexpr uint64_t kHuge2mBytes       = 2ull << 20;
constexpr uint64_t kHuge2mPages       = kHuge2mBytes / kPage;
constexpr uint32_t kIbNeedFlags       = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_EXECUTABLE;

// ---- Feature boot-arg helpers ----------------------------------------------
constexpr bool dcc_boot_enabled(bool present, uint32_t val) {
    return !present || val != 0u;
}
constexpr bool hugepage_boot_enabled(bool present, uint32_t val) {
    return !present || val != 0u;
}
constexpr bool async_compute_boot_enabled(bool present, uint32_t val) {
    return !present || val != 0u;
}
constexpr bool async_compute_active(bool kcqMapped, bool kcqTestPassed, bool bootArgOn) {
    return kcqMapped && kcqTestPassed && bootArgOn;
}

// ---- BO zeroing & alignment policy -----------------------------------------
enum BoZeroKind : uint32_t {
    kBoZeroBar0  = 0u,
    kBoZeroSdma  = 1u,
    kBoZeroGfxPt = 2u,
};

constexpr BoZeroKind bo_zero_kind(bool isVis, bool isDcc) {
    if (isDcc) return kBoZeroGfxPt;
    return isVis ? kBoZeroBar0 : kBoZeroSdma;
}
constexpr bool bo_needs_bar0_zero(bool isVis, bool isDcc) {
    return isVis && !isDcc;
}
constexpr bool bo_needs_free_gl2_inv(bool isVis, bool isDcc) {
    return isVis && isDcc;
}
constexpr uint64_t bo_alloc_align(uint64_t size, uint64_t reqAlign, bool hugepageOn) {
    if (hugepageOn && size >= kHuge2mBytes && (size & (kHuge2mBytes - 1ull)) == 0ull && reqAlign < kHuge2mBytes) {
        return kHuge2mBytes;
    }
    return reqAlign;
}

// Placement preferred for a range-allocated BO, so that its 2 MiB pages can be mapped as huge pages
// whatever its size is. Not a requirement: a fragmented pool still serves the BO at reqAlign.
// A size that is not a multiple of 2 MiB leaves a gap, and a BO that no longer fits falls back to
// system memory, so those sizes stop asking once less than a fifth of the pool is free.
constexpr uint64_t bo_place_align(uint64_t size, uint64_t reqAlign, uint64_t poolFree, uint64_t poolSize,
                                  bool align2mOn) {
    if (!align2mOn || size < kHuge2mBytes || reqAlign >= kHuge2mBytes) return reqAlign;
    const bool leavesGap = (size & (kHuge2mBytes - 1ull)) != 0ull;
    return leavesGap && poolFree < poolSize / 5ull ? reqAlign : kHuge2mBytes;
}

// ---- Seqno ring tagging (bit 62 = Compute, bit 61 = VCN, bit 59 = JPEG) ----
constexpr uint64_t kSeqRingTagMask =
    RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN | RDNA4N_SEQ_RING_JPEG;

constexpr bool seq_is_compute(uint64_t seq) {
    return seq != RDNA4N_SEQ_LAST &&
           (seq & kSeqRingTagMask) == RDNA4N_SEQ_RING_COMPUTE;
}
constexpr bool seq_is_vcn(uint64_t seq) {
    return seq != RDNA4N_SEQ_LAST &&
           (seq & kSeqRingTagMask) == RDNA4N_SEQ_RING_VCN;
}
constexpr bool seq_is_jpeg(uint64_t seq) {
    return seq != RDNA4N_SEQ_LAST &&
           (seq & kSeqRingTagMask) == RDNA4N_SEQ_RING_JPEG;
}
constexpr bool seq_tags_valid(uint64_t seq) {
    if (seq == RDNA4N_SEQ_LAST) return true;
    const uint64_t tags = seq & kSeqRingTagMask;
    return tags == 0ull || (tags & (tags - 1ull)) == 0ull;
}
constexpr uint64_t seq_raw(uint64_t seq) {
    return seq & ~kSeqRingTagMask;
}
constexpr uint32_t seq_ring_index(uint64_t seq) {
    if (seq_is_compute(seq)) return 1u;
    if (seq_is_vcn(seq))     return 2u;
    if (seq_is_jpeg(seq))    return 3u;
    return 0u;
}
constexpr uint64_t seq_with_ring(uint64_t raw, bool compute) {
    const uint64_t r = seq_raw(raw);
    return compute ? (r | RDNA4N_SEQ_RING_COMPUTE) : r;
}
constexpr uint64_t seq_with_vcn(uint64_t raw) {
    return seq_raw(raw) | RDNA4N_SEQ_RING_VCN;
}
constexpr uint64_t seq_with_jpeg(uint64_t raw) {
    return seq_raw(raw) | RDNA4N_SEQ_RING_JPEG;
}

// ---- GTT limits ------------------------------------------------------------
struct GttLimits {
    uint64_t cap;
    uint64_t maxBo;
};

// Unify the global wired system-memory cap (gSysHeldBytes across GTT and
// host-import BOs) to RAM/2 aligned to 2 MiB and bounded by kGttCapMax (64 GiB),
// falling back to kGttCapLegacy (512 MiB) when physical RAM is unknown.
constexpr uint64_t sys_wired_cap(uint64_t physMemBytes) {
    if (physMemBytes == 0ull) return kGttCapLegacy;
    uint64_t cap = (physMemBytes / 2ull) & ~(kHuge2mBytes - 1ull);
    if (cap > kGttCapMax) cap = kGttCapMax;
    return cap;
}

constexpr GttLimits gtt_limits(uint64_t physMemBytes, bool ws) {
    (void)ws;
    if (physMemBytes == 0ull) return GttLimits{ kGttCapLegacy, kGttMaxBoLegacy };
    const uint64_t cap = sys_wired_cap(physMemBytes);
    uint64_t maxBo = (cap / 2ull) & ~(kHuge2mBytes - 1ull);
    if (maxBo < kGttMaxBoLegacy) maxBo = cap >= kGttMaxBoLegacy ? kGttMaxBoLegacy : cap;
    if (maxBo > kGttMaxBoMax)    maxBo = kGttMaxBoMax;
    if (maxBo > cap)             maxBo = cap;
    return GttLimits{ cap, maxBo };
}

// Reserve 256 MiB of global GTT headroom for host-memory imports (CoreAnimation
// writable client backing) whenever the global GTT cap is >= 1 GiB so bulk GTT
// BOs trigger userspace flush/BAR0 spill before starving n1c_bo_import_host.
constexpr uint64_t gtt_bo_global_cap(uint64_t sysCap) {
    return (sysCap >= (1ull << 30) && sysCap > kGttHostImportReserve)
               ? (sysCap - kGttHostImportReserve)
               : sysCap;
}

// ---- BO placement ----------------------------------------------------------
enum PlaceKind : uint32_t {
    kPlaceVis = 0u,
    kPlaceGtt = 1u,
};

struct Place {
    uint32_t rc;
    uint32_t kind;
    uint64_t size;
    uint64_t align;
    bool     hiOk;
    bool     uc;
    bool     dcc;
};

constexpr bool is_pow2_u64(uint64_t v) {
    return v != 0ull && (v & (v - 1ull)) == 0ull;
}

constexpr Place place_decide(uint64_t reqSize, uint64_t reqAlign, uint64_t domains, uint64_t flags) {
    Place p { kOk, kPlaceVis, 0ull, kPage, false, false, false };
    if (reqSize == 0ull || reqSize > kMaxBoBytes) { p.rc = kBadArg; return p; }
    if (reqAlign != 0ull && (!is_pow2_u64(reqAlign) || reqAlign > kMaxBoAlign)) {
        p.rc = kBadArg;
        return p;
    }
    const uint64_t knownDomains = RDNA4N_GEM_DOMAIN_VRAM | RDNA4N_GEM_DOMAIN_GTT;
    if (domains == 0ull || (domains & ~knownDomains) != 0ull) {
        p.rc = kUnsupported;
        return p;
    }
    const uint64_t allowedFlags =
        RDNA4N_GEM_CPU_ACCESS_REQUIRED | RDNA4N_GEM_NO_CPU_ACCESS |
        RDNA4N_GEM_CPU_GTT_USWC | RDNA4N_GEM_VRAM_CLEARED |
        RDNA4N_GEM_VRAM_CONTIGUOUS | RDNA4N_GEM_VM_ALWAYS_VALID |
        RDNA4N_GEM_EXPLICIT_SYNC | RDNA4N_GEM_UNCACHED |
        RDNA4N_GEM_DISCARDABLE | RDNA4N_GEM_GFX12_DCC |
        RDNA4N_GEM_VIRTIO_SHARED;
    if ((flags & ~allowedFlags) != 0ull) {
        p.rc = kUnsupported;
        return p;
    }

    p.size  = (reqSize + (kPage - 1ull)) & ~(kPage - 1ull);
    p.align = reqAlign < kPage ? kPage : reqAlign;
    p.kind  = (domains & RDNA4N_GEM_DOMAIN_VRAM) != 0ull ? kPlaceVis : kPlaceGtt;
    p.uc    = (flags & RDNA4N_GEM_UNCACHED) != 0ull;
    p.hiOk  = (p.kind == kPlaceVis) &&
              ((flags & RDNA4N_GEM_NO_CPU_ACCESS) != 0ull) &&
              ((flags & RDNA4N_GEM_CPU_ACCESS_REQUIRED) == 0ull);
    p.dcc   = (p.kind == kPlaceVis) &&
              ((flags & RDNA4N_GEM_GFX12_DCC) != 0ull) &&
              ((flags & RDNA4N_GEM_NO_CPU_ACCESS) != 0ull) &&
              ((flags & RDNA4N_GEM_CPU_ACCESS_REQUIRED) == 0ull) &&
              !p.uc;
    return p;
}

// ---- GemVa validation & leaf flags -----------------------------------------
struct VaReq {
    uint32_t rc;
    uint64_t stripped;
};

constexpr bool vm_flags_ok(uint32_t flags) {
    const uint32_t mtype = flags & RDNA4N_VM_MTYPE_MASK;
    if (mtype != RDNA4N_VM_MTYPE_DEFAULT &&
        mtype != RDNA4N_VM_MTYPE_NC &&
        mtype != RDNA4N_VM_MTYPE_WC &&
        mtype != RDNA4N_VM_MTYPE_CC &&
        mtype != RDNA4N_VM_MTYPE_UC &&
        mtype != RDNA4N_VM_MTYPE_RW) {
        return false;
    }
    const uint32_t allowed =
        RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE | RDNA4N_VM_PAGE_EXECUTABLE |
        RDNA4N_VM_PAGE_PRT | RDNA4N_VM_MTYPE_MASK |
        RDNA4N_VM_PAGE_NOALLOC | RDNA4N_VM_DELAY_UPDATE;
    return (flags & ~allowed) == 0u;
}

constexpr uint32_t pt_va_precheck(uint64_t vaCanon, uint64_t pages) {
    if (pages == 0ull || (vaCanon & (kPage - 1ull)) != 0ull) return kBadArg;
    if (!va_is_canonical(vaCanon)) return kBadArg;
    const uint64_t stripped = va_strip(vaCanon);
    if (stripped < kVaFirst) return kBadArg;
    if (pages > (kMaxPfn - (stripped >> kPageShift))) return kBadArg;
    if (garnet_sq_trap::sq_trap_va_overlaps_reserved(stripped, pages * kPage)) return kBadArg;
    const uint64_t lastByte = stripped + pages * kPage - 1ull;
    // Reject ranges crossing the 48-bit sign-extension seam (bit 47 flips).
    if (((stripped ^ lastByte) & kVaSignBit) != 0ull) return kBadArg;
    return kOk;
}

constexpr VaReq gemva_check(uint32_t op, uint32_t handle, uint32_t pad, uint32_t flags,
                            uint64_t va, uint64_t off, uint64_t size,
                            uint64_t timelinePoint, uint32_t syncobjOut,
                            uint32_t numSyncobj, uint64_t inputFence) {
    VaReq r { kBadArg, 0ull };
    if (pad != 0u || timelinePoint != 0ull || syncobjOut != 0u || numSyncobj != 0u || inputFence != 0ull) {
        return r;
    }
    if (op < RDNA4N_VA_OP_MAP || op > RDNA4N_VA_OP_REPLACE) return r;
    if (size == 0ull || ((va | off | size) & (kPage - 1ull)) != 0ull) return r;
    if (pt_va_precheck(va, size >> kPageShift) != kOk) return r;

    const bool prt = (flags & RDNA4N_VM_PAGE_PRT) != 0u;
    if (op == RDNA4N_VA_OP_CLEAR) {
        if (handle != 0u || off != 0ull) return r;
        if (flags != 0u && !vm_flags_ok(flags)) return r;
    } else if (op == RDNA4N_VA_OP_UNMAP) {
        if (prt && handle != 0u) return r;
        if (!prt && handle == 0u) return r;
    } else {
        // MAP or REPLACE
        if (!vm_flags_ok(flags)) return r;
        if (prt) {
            if (handle != 0u || off != 0ull) return r;
        } else {
            if (handle == 0u) return r;
        }
    }
    r.rc       = kOk;
    r.stripped = va_strip(va);
    return r;
}

constexpr bool range_in_bo(uint64_t off, uint64_t size, uint64_t boSize) {
    return off <= boSize && size <= boSize - off;
}

constexpr uint64_t leaf_flags(uint32_t vmFlags, bool boUc, bool sys, bool dcc = false) {
    if ((vmFlags & RDNA4N_VM_PAGE_PRT) != 0u) {
        return kPtePrtLeaf;
    }
    uint64_t lf = kPteValid;
    if ((vmFlags & RDNA4N_VM_PAGE_READABLE) != 0u)   lf |= kPteRead;
    if ((vmFlags & RDNA4N_VM_PAGE_WRITEABLE) != 0u)  lf |= kPteWrite;
    if ((vmFlags & RDNA4N_VM_PAGE_EXECUTABLE) != 0u) lf |= kPteExec;
    if (sys) lf |= kPteSystem | kPteSnooped;
    if (boUc || (vmFlags & RDNA4N_VM_MTYPE_MASK) == RDNA4N_VM_MTYPE_UC) {
        lf |= kPteMtypeUC;
    }
    if (dcc && !sys) lf |= kPteDcc;
    return lf;
}

// ---- Handle / context table helpers ----------------------------------------
constexpr uint32_t lowest_free(const uint8_t *used, uint32_t lo, uint32_t hi) {
    for (uint32_t i = lo; i <= hi; ++i) {
        if (used[i] == 0u) return i;
    }
    return 0u;
}

constexpr bool id_live(const uint8_t *used, uint32_t maxId, uint32_t id) {
    return id >= 1u && id <= maxId && used[id] != 0u;
}

constexpr bool would_exceed(uint64_t held, uint64_t add, uint64_t cap) {
    return held > cap || add > cap - held;
}

// ---- VA interval table & sorted index --------------------------------------
struct VaEnt {
    uint64_t start;
    uint64_t size;
    uint64_t off;
    uint32_t handle;
    uint32_t flags;
};

constexpr bool va_ent_used(const VaEnt &e) {
    return e.size != 0ull;
}
constexpr bool va_ent_is_prt(const VaEnt &e) {
    return e.size != 0ull && (e.flags & RDNA4N_VM_PAGE_PRT) != 0u;
}

inline int va_insert(VaEnt *t, uint32_t cap, const VaEnt &e) {
    for (uint32_t i = 0u; i < cap; ++i) {
        if (!va_ent_used(t[i])) {
            t[i] = e;
            return static_cast<int>(i);
        }
    }
    return -1;
}

inline int va_overlap(const VaEnt *t, uint32_t cap, uint64_t start, uint64_t size) {
    if (size == 0ull || start > ~0ull - size) return -1;
    const uint64_t end = start + size;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (!va_ent_used(t[i])) continue;
        const uint64_t eEnd = t[i].start + t[i].size;
        if (start < eEnd && t[i].start < end) return static_cast<int>(i);
    }
    return -1;
}

inline int va_find_exact(const VaEnt *t, uint32_t cap, uint32_t handle, uint64_t start, uint64_t size) {
    for (uint32_t i = 0u; i < cap; ++i) {
        if (va_ent_used(t[i]) && t[i].handle == handle && t[i].start == start && t[i].size == size) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

inline uint32_t va_count_handle(const VaEnt *t, uint32_t cap, uint32_t handle) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (va_ent_used(t[i]) && t[i].handle == handle) ++n;
    }
    return n;
}

inline uint32_t va_remove_handle(VaEnt *t, uint32_t cap, uint32_t handle) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (va_ent_used(t[i]) && t[i].handle == handle) {
            t[i] = VaEnt{};
            ++n;
        }
    }
    return n;
}

inline uint32_t va_remove_prt(VaEnt *t, uint32_t cap) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (va_ent_is_prt(t[i])) {
            t[i] = VaEnt{};
            ++n;
        }
    }
    return n;
}

struct PrtStats {
    uint32_t maps;
    uint64_t pages;
};

inline PrtStats va_prt_stats(const VaEnt *t, uint32_t cap) {
    PrtStats s { 0u, 0ull };
    for (uint32_t i = 0u; i < cap; ++i) {
        if (va_ent_is_prt(t[i])) {
            ++s.maps;
            s.pages += t[i].size >> kPageShift;
        }
    }
    return s;
}

struct VaRangePlan {
    uint32_t overlapping;
    uint32_t fullRemoved;
    uint32_t splits;
    uint32_t freeSlots;
};

inline VaRangePlan va_range_plan(const VaEnt *t, uint32_t cap, uint64_t start, uint64_t size) {
    VaRangePlan p { 0u, 0u, 0u, 0u };
    const uint64_t end = start + size;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (!va_ent_used(t[i])) { ++p.freeSlots; continue; }
        const uint64_t eStart = t[i].start, eEnd = t[i].start + t[i].size;
        if (start >= eEnd || eStart >= end) continue;
        ++p.overlapping;
        if (start <= eStart && end >= eEnd) {
            ++p.fullRemoved;
        } else if (start > eStart && end < eEnd) {
            ++p.splits;
        }
    }
    return p;
}

constexpr bool va_clear_fits(const VaRangePlan &p) {
    return p.freeSlots + p.fullRemoved >= p.splits;
}

constexpr bool va_replace_fits(const VaRangePlan &p) {
    return p.freeSlots + p.fullRemoved >= p.splits + 1u;
}

inline bool va_carve(VaEnt *t, uint32_t cap, uint64_t start, uint64_t size) {
    const VaRangePlan plan = va_range_plan(t, cap, start, size);
    if (!va_clear_fits(plan)) return false;
    const uint64_t end = start + size;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (!va_ent_used(t[i])) continue;
        const uint64_t eStart = t[i].start, eEnd = t[i].start + t[i].size;
        if (start >= eEnd || eStart >= end) continue;
        if (start <= eStart && end >= eEnd) {
            t[i] = VaEnt{};
        } else if (start > eStart && end < eEnd) {
            const uint64_t headSz = start - eStart;
            const uint64_t tailSz = eEnd - end;
            const uint64_t tailOff = va_ent_is_prt(t[i]) ? 0ull : (t[i].off + (end - eStart));
            const VaEnt tail { end, tailSz, tailOff, t[i].handle, t[i].flags };
            t[i].size = headSz;
            if (va_insert(t, cap, tail) < 0) return false;
        } else if (start <= eStart) {
            const uint64_t cut = end - eStart;
            t[i].start = end;
            t[i].size -= cut;
            if (!va_ent_is_prt(t[i])) t[i].off += cut;
        } else {
            t[i].size = start - eStart;
        }
    }
    return true;
}

inline bool va_replace_apply(VaEnt *t, uint32_t cap, const VaEnt &ne) {
    const VaRangePlan plan = va_range_plan(t, cap, ne.start, ne.size);
    if (!va_replace_fits(plan)) return false;
    if (!va_carve(t, cap, ne.start, ne.size)) return false;
    return va_insert(t, cap, ne) >= 0;
}

inline bool va_exec_entry_ok(const VaEnt &e) {
    return va_ent_used(e) && !va_ent_is_prt(e) && ((e.flags & kIbNeedFlags) == kIbNeedFlags);
}

inline bool va_exec_covered(const VaEnt *t, uint32_t cap, uint64_t start, uint32_t bytes) {
    if (bytes == 0u || start > ~0ull - static_cast<uint64_t>(bytes)) return false;
    uint64_t cur = start;
    const uint64_t end = start + static_cast<uint64_t>(bytes);
    for (uint32_t steps = 0u; cur < end && steps <= cap; ++steps) {
        bool advanced = false;
        for (uint32_t i = 0u; i < cap; ++i) {
            if (!va_exec_entry_ok(t[i])) continue;
            const uint64_t eEnd = t[i].start + t[i].size;
            if (cur >= t[i].start && cur < eEnd) {
                cur = eEnd;
                advanced = true;
                break;
            }
        }
        if (!advanced) return false;
    }
    return cur >= end;
}

inline bool va_exec_covered_hint(const VaEnt *t, uint32_t cap, uint64_t start,
                                 uint32_t bytes, uint32_t *hint) {
    if (bytes == 0u || start > ~0ull - static_cast<uint64_t>(bytes)) return false;
    const uint64_t end = start + static_cast<uint64_t>(bytes);
    if (hint != nullptr && *hint < cap) {
        const VaEnt &e = t[*hint];
        if (va_exec_entry_ok(e) && start >= e.start && (end - e.start) <= e.size) {
            return true;
        }
    }
    uint64_t cur = start;
    uint32_t hitSlot = cap;
    for (uint32_t steps = 0u; cur < end && steps <= cap; ++steps) {
        bool advanced = false;
        for (uint32_t i = 0u; i < cap; ++i) {
            if (!va_exec_entry_ok(t[i])) continue;
            const uint64_t eEnd = t[i].start + t[i].size;
            if (cur >= t[i].start && cur < eEnd) {
                if (cur == start) hitSlot = i;
                cur = eEnd;
                advanced = true;
                break;
            }
        }
        if (!advanced) return false;
    }
    if (cur >= end) {
        if (hint != nullptr && hitSlot < cap) *hint = hitSlot;
        return true;
    }
    return false;
}

// ---- O(log N) sorted VA index helpers --------------------------------------
inline uint32_t va_idx_lower_bound(const VaEnt *maps, const uint16_t *order,
                                   uint32_t count, uint64_t start) {
    uint32_t lo = 0u, hi = count;
    while (lo < hi) {
        const uint32_t mid = lo + ((hi - lo) >> 1);
        if (maps[order[mid]].start < start) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}

inline uint32_t va_idx_alloc_slot(const VaEnt *maps, uint32_t cap, uint32_t &freeHint) {
    if (cap == 0u) return 0u;
    uint32_t start = freeHint < cap ? freeHint : 0u;
    for (uint32_t k = 0u; k < cap; ++k) {
        const uint32_t idx = (start + k < cap) ? (start + k) : (start + k - cap);
        if (!va_ent_used(maps[idx])) {
            freeHint = (idx + 1u < cap) ? (idx + 1u) : 0u;
            return idx;
        }
    }
    return cap;
}

inline void va_idx_insert_at(VaEnt *maps, uint16_t *order, uint32_t &count,
                             uint32_t &highWater, uint32_t slot, const VaEnt &e) {
    maps[slot] = e;
    const uint32_t pos = va_idx_lower_bound(maps, order, count, e.start);
    for (uint32_t i = count; i > pos; --i) order[i] = order[i - 1u];
    order[pos] = static_cast<uint16_t>(slot);
    ++count;
    if (slot + 1u > highWater) highWater = slot + 1u;
}

inline void va_idx_erase_pos(VaEnt *maps, uint16_t *order, uint32_t &count,
                             uint32_t &freeHint, uint32_t pos) {
    const uint32_t slot = order[pos];
    maps[slot] = VaEnt{};
    for (uint32_t i = pos; i + 1u < count; ++i) order[i] = order[i + 1u];
    --count;
    if (slot < freeHint) freeHint = slot;
}

inline int va_idx_overlap(const VaEnt *maps, const uint16_t *order, uint32_t count,
                          uint64_t start, uint64_t size) {
    if (size == 0ull || start > ~0ull - size || count == 0u) return -1;
    const uint64_t end = start + size;
    const uint32_t pos = va_idx_lower_bound(maps, order, count, start);
    if (pos > 0u) {
        const uint32_t prev = order[pos - 1u];
        if (maps[prev].start + maps[prev].size > start) return static_cast<int>(prev);
    }
    if (pos < count) {
        const uint32_t cur = order[pos];
        if (maps[cur].start < end) return static_cast<int>(cur);
    }
    return -1;
}

inline int va_idx_find_exact(const VaEnt *maps, const uint16_t *order, uint32_t count,
                             uint32_t handle, uint64_t start, uint64_t size) {
    const uint32_t pos = va_idx_lower_bound(maps, order, count, start);
    if (pos < count) {
        const uint32_t slot = order[pos];
        const VaEnt &e = maps[slot];
        if (e.start == start && e.size == size && e.handle == handle) return static_cast<int>(slot);
    }
    return -1;
}

inline int va_idx_find_covering(const VaEnt *maps, const uint16_t *order, uint32_t count,
                                uint64_t va) {
    if (count == 0u) return -1;
    uint32_t lo = 0u, hi = count;
    while (lo < hi) {
        const uint32_t mid = lo + ((hi - lo) >> 1);
        if (maps[order[mid]].start <= va) lo = mid + 1u;
        else hi = mid;
    }
    if (lo == 0u) return -1;
    const uint32_t slot = order[lo - 1u];
    const VaEnt &e = maps[slot];
    return (va >= e.start && (va - e.start) < e.size) ? static_cast<int>(slot) : -1;
}

inline bool va_idx_exec_covered_hint(const VaEnt *maps, uint32_t cap,
                                     const uint16_t *order, uint32_t count,
                                     uint64_t start, uint32_t bytes, uint32_t *hint) {
    if (bytes == 0u || start > ~0ull - static_cast<uint64_t>(bytes)) return false;
    const uint64_t end = start + static_cast<uint64_t>(bytes);
    if (hint != nullptr && *hint < cap) {
        const VaEnt &e = maps[*hint];
        if (va_exec_entry_ok(e) && start >= e.start && (end - e.start) <= e.size) {
            return true;
        }
    }
    if (count == 0u) return false;
    uint32_t lo = 0u, hi = count;
    while (lo < hi) {
        const uint32_t mid = lo + ((hi - lo) >> 1);
        if (maps[order[mid]].start <= start) lo = mid + 1u;
        else hi = mid;
    }
    if (lo == 0u) return false;
    uint32_t pos = lo - 1u;
    uint64_t cur = start;
    const uint32_t firstSlot = order[pos];
    while (cur < end && pos < count) {
        const VaEnt &e = maps[order[pos]];
        if (!va_exec_entry_ok(e) || cur < e.start) return false;
        const uint64_t eEnd = e.start + e.size;
        if (cur >= eEnd) return false;
        cur = eEnd;
        ++pos;
    }
    if (cur >= end) {
        if (hint != nullptr) *hint = firstSlot;
        return true;
    }
    return false;
}

inline VaRangePlan va_idx_range_plan(const VaEnt *maps, uint32_t cap,
                                     const uint16_t *order, uint32_t count,
                                     uint64_t start, uint64_t size) {
    VaRangePlan p { 0u, 0u, 0u, cap - count };
    const uint64_t end = start + size;
    uint32_t pos = va_idx_lower_bound(maps, order, count, start);
    if (pos > 0u && maps[order[pos - 1u]].start + maps[order[pos - 1u]].size > start) --pos;
    while (pos < count) {
        const VaEnt &e = maps[order[pos]];
        if (e.start >= end) break;
        const uint64_t eEnd = e.start + e.size;
        if (eEnd > start) {
            ++p.overlapping;
            if (start <= e.start && end >= eEnd) ++p.fullRemoved;
            else if (start > e.start && end < eEnd) ++p.splits;
        }
        ++pos;
    }
    return p;
}

template <class OnDeltaFn>
inline bool va_idx_carve(VaEnt *maps, uint32_t cap, uint16_t *order, uint32_t &count,
                         uint32_t &freeHint, uint32_t &highWater,
                         uint64_t start, uint64_t size, OnDeltaFn &&onDelta) {
    const VaRangePlan plan = va_idx_range_plan(maps, cap, order, count, start, size);
    if (!va_clear_fits(plan)) return false;
    const uint64_t end = start + size;
    uint32_t pos = va_idx_lower_bound(maps, order, count, start);
    if (pos > 0u && maps[order[pos - 1u]].start + maps[order[pos - 1u]].size > start) --pos;
    while (pos < count) {
        const uint32_t slot = order[pos];
        VaEnt &e = maps[slot];
        if (e.start >= end) break;
        const uint64_t eStart = e.start, eEnd = e.start + e.size;
        if (eEnd <= start) { ++pos; continue; }
        if (start <= eStart && end >= eEnd) {
            const uint32_t h = e.handle;
            va_idx_erase_pos(maps, order, count, freeHint, pos);
            if (h != 0u) onDelta(h, -1);
            continue;
        }
        if (start > eStart && end < eEnd) {
            const uint64_t tailOff = va_ent_is_prt(e) ? 0ull : (e.off + (end - eStart));
            const VaEnt tail { end, eEnd - end, tailOff, e.handle, e.flags };
            e.size = start - eStart;
            const uint32_t ns = va_idx_alloc_slot(maps, cap, freeHint);
            if (ns >= cap) return false;
            va_idx_insert_at(maps, order, count, highWater, ns, tail);
            if (tail.handle != 0u) onDelta(tail.handle, +1);
            break;
        }
        if (start <= eStart) {
            const uint64_t cut = end - eStart;
            e.start = end;
            e.size -= cut;
            if (!va_ent_is_prt(e)) e.off += cut;
            ++pos;
        } else {
            e.size = start - eStart;
            ++pos;
        }
    }
    return true;
}

template <class OnDeltaFn>
inline bool va_idx_replace_apply(VaEnt *maps, uint32_t cap, uint16_t *order, uint32_t &count,
                                 uint32_t &freeHint, uint32_t &highWater,
                                 const VaEnt &ne, OnDeltaFn &&onDelta) {
    const VaRangePlan plan = va_idx_range_plan(maps, cap, order, count, ne.start, ne.size);
    if (!va_replace_fits(plan)) return false;
    if (!va_idx_carve(maps, cap, order, count, freeHint, highWater, ne.start, ne.size, onDelta)) {
        return false;
    }
    const uint32_t ns = va_idx_alloc_slot(maps, cap, freeHint);
    if (ns >= cap) return false;
    va_idx_insert_at(maps, order, count, highWater, ns, ne);
    if (ne.handle != 0u) onDelta(ne.handle, +1);
    return true;
}

inline PrtStats va_idx_prt_stats(const VaEnt *maps, const uint16_t *order, uint32_t count) {
    PrtStats s { 0u, 0ull };
    for (uint32_t i = 0u; i < count; ++i) {
        const VaEnt &e = maps[order[i]];
        if (va_ent_is_prt(e)) {
            ++s.maps;
            s.pages += e.size >> kPageShift;
        }
    }
    return s;
}

inline uint32_t va_idx_remove_prt(VaEnt *maps, uint16_t *order, uint32_t &count,
                                  uint32_t &freeHint, uint32_t &highWater) {
    (void)highWater;
    uint32_t removed = 0u;
    uint32_t out = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t slot = order[i];
        if (va_ent_is_prt(maps[slot])) {
            maps[slot] = VaEnt{};
            if (slot < freeHint) freeHint = slot;
            ++removed;
        } else {
            order[out++] = static_cast<uint16_t>(slot);
        }
    }
    count = out;
    return removed;
}

inline uint32_t va_idx_remove_handle(VaEnt *maps, uint16_t *order, uint32_t &count,
                                     uint32_t &freeHint, uint32_t handle) {
    uint32_t removed = 0u;
    uint32_t out = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t slot = order[i];
        if (va_ent_used(maps[slot]) && maps[slot].handle == handle) {
            maps[slot] = VaEnt{};
            if (slot < freeHint) freeHint = slot;
            ++removed;
        } else {
            order[out++] = static_cast<uint16_t>(slot);
        }
    }
    count = out;
    return removed;
}

// ---- Page-table quotas -----------------------------------------------------
constexpr uint64_t pt_leaf_tables(uint64_t pages) {
    return (pages + 511ull) / 512ull;
}

constexpr uint64_t pt_bytes_upper(uint64_t pages) {
    const uint64_t ptbs = pt_leaf_tables(pages);
    const uint64_t pdb0s = (ptbs + 511ull) / 512ull;
    const uint64_t pdb1s = (pdb0s + 511ull) / 512ull;
    // Upper bound includes PDB0/PDB1 directories plus slight seam slack.
    const uint64_t dirs = (pdb0s + pdb1s + 7ull) & ~7ull;
    return (ptbs + dirs) * kPage;
}

constexpr bool pt_client_ok(uint64_t usedBytes, uint64_t addBytes) {
    return !would_exceed(usedBytes, addBytes, kPtCap);
}

constexpr uint64_t pt_global_cap(uint64_t visTotal, uint64_t maxCap = kPtGlobalCapMax) {
    const uint64_t q = visTotal / 4ull;
    return q < maxCap ? q : maxCap;
}

constexpr bool pt_global_ok(uint64_t globalUsed, uint64_t addBytes,
                            uint64_t visTotal, uint64_t visFree,
                            uint64_t maxCap = kPtGlobalCapMax) {
    const uint64_t cap = pt_global_cap(visTotal, maxCap);
    return !would_exceed(globalUsed, addBytes, cap) && addBytes <= visFree;
}

// ---- 4-level GFX12 page-table walker & transactional mappers ---------------
template <class Mem>
inline uint64_t pt_walk(uint64_t rootPa, uint64_t va, Mem &mem, uint64_t *leafOut) {
    if (leafOut) *leafOut = 0ull;
    if (rootPa == 0ull) return 0ull;
    const uint64_t e2 = mem.rd(rootPa, idx_pdb2(va));
    if (!entry_valid(e2) || entry_is_leaf(e2)) return 0ull;
    const uint64_t e1 = mem.rd(entry_pa(e2), idx_pdb1(va));
    if (!entry_valid(e1) || entry_is_leaf(e1)) return 0ull;
    const uint64_t e0 = mem.rd(entry_pa(e1), idx_pdb0(va));
    if (entry_is_huge2m(e0)) {
        if (leafOut) *leafOut = e0;
        return entry_pa(e0) + (va & (kHuge2mBytes - 1ull));
    }
    if (!entry_valid(e0) || entry_is_leaf(e0)) return 0ull;
    const uint64_t leaf = mem.rd(entry_pa(e0), idx_ptb(va));
    if (leafOut) *leafOut = leaf;
    if (!entry_valid(leaf) || !entry_is_leaf(leaf)) return 0ull;
    return entry_pa(leaf) + (va & (kPage - 1ull));
}

template <class Mem>
inline uint64_t pt_ensure_child(uint64_t tblPa, uint32_t idx, Mem &mem) {
    const uint64_t e = mem.rd(tblPa, idx);
    if (entry_valid(e) && !entry_is_leaf(e)) return entry_pa(e);
    if (e != 0ull) return 0ull;
    const uint64_t child = mem.alloc_page();
    if (child == 0ull) return 0ull;
    mem.wr(tblPa, idx, pde_encode(child));
    return child;
}

// Takes a table without entries out of use, so that its 2 MiB slot can hold a huge leaf.
// Allocators without retire_table(), or without room for it, keep the table and its 4 KiB pages.
template <class Mem>
inline auto pt_retire_empty(Mem &mem, uint64_t ptb, int) -> decltype(mem.retire_table(ptb)) {
    return mem.retire_table(ptb);
}
template <class Mem>
inline bool pt_retire_empty(Mem &, uint64_t, long) { return false; }

struct SplitUndo {
    uint64_t pdb0Pa;
    uint32_t idx0;
    uint64_t origLeaf;
};

template <class Mem>
inline uint64_t pt_split_huge2m(uint64_t pdb0Pa, uint32_t idx0, uint64_t hugeLeaf,
                                Mem &mem, SplitUndo *undoBuf, uint32_t &undoN, uint32_t undoCap) {
    const uint64_t ptb = mem.alloc_page();
    if (ptb == 0ull) return 0ull;
    const uint64_t basePa = entry_pa(hugeLeaf);
    const uint64_t childFlags = (hugeLeaf & ~kPtePaMask & ~kPteFragMask);
    for (uint32_t i = 0u; i < 512u; ++i) {
        mem.wr(ptb, i, pte_encode(basePa + static_cast<uint64_t>(i) * kPage, childFlags));
    }
    if (undoBuf != nullptr && undoN < undoCap) {
        undoBuf[undoN++] = SplitUndo{ pdb0Pa, idx0, hugeLeaf };
    }
    mem.wr(pdb0Pa, idx0, pde_encode(ptb));
    return ptb;
}

template <class Mem>
inline void pt_apply_split_undo(Mem &mem, const SplitUndo *undoBuf, uint32_t undoN) {
    for (uint32_t i = undoN; i > 0u; --i) {
        mem.wr(undoBuf[i - 1u].pdb0Pa, undoBuf[i - 1u].idx0, undoBuf[i - 1u].origLeaf);
    }
}

template <class Mem>
inline void pt_unmap(uint64_t rootPa, uint64_t va, uint64_t pages, Mem &mem) {
    if (rootPa == 0ull || pages == 0ull) return;
    for (uint64_t p = 0ull; p < pages;) {
        const uint64_t v = va + p * kPage;
        const uint64_t rem = pages - p;
        const uint64_t e2 = mem.rd(rootPa, idx_pdb2(v));
        if (!entry_valid(e2) || entry_is_leaf(e2)) {
            const uint64_t skip = (512ull * 512ull * 512ull) - ((v >> kPageShift) & ((512ull * 512ull * 512ull) - 1ull));
            p += skip < rem ? skip : rem;
            continue;
        }
        const uint64_t e1 = mem.rd(entry_pa(e2), idx_pdb1(v));
        if (!entry_valid(e1) || entry_is_leaf(e1)) {
            const uint64_t skip = (512ull * 512ull) - ((v >> kPageShift) & ((512ull * 512ull) - 1ull));
            p += skip < rem ? skip : rem;
            continue;
        }
        const uint64_t pdb0 = entry_pa(e1);
        const uint32_t i0 = idx_pdb0(v);
        const uint64_t e0 = mem.rd(pdb0, i0);
        const uint32_t iPtb = idx_ptb(v);
        const uint64_t run = (512ull - iPtb) < rem ? (512ull - iPtb) : rem;
        if (entry_is_huge2m(e0)) {
            if (iPtb == 0u && run == kHuge2mPages) {
                mem.wr(pdb0, i0, 0ull);
            }
            p += run;
            continue;
        }
        if (!entry_valid(e0) || entry_is_leaf(e0)) {
            p += run;
            continue;
        }
        const uint64_t ptb = entry_pa(e0);
        for (uint64_t k = 0ull; k < run; ++k) mem.wr(ptb, iPtb + static_cast<uint32_t>(k), 0ull);
        p += run;
    }
}

template <class Mem>
inline uint32_t pt_unmap_tx(uint64_t rootPa, uint64_t va, uint64_t pages, Mem &mem) {
    if (rootPa == 0ull) return kBadArg;
    if (pt_va_precheck(va, pages) != kOk) return kBadArg;
    const auto snap = mem.snapshot();
    SplitUndo undo[2] {};
    uint32_t undoN = 0u;

    // Pass 1: split any boundary 2 MiB huge pages (at most head and tail = 2 splits) before clearing any leaf.
    const uint64_t firstVa = va;
    const uint64_t lastVa  = va + (pages - 1ull) * kPage;
    const uint64_t checkVas[2] = { firstVa, lastVa };
    const uint32_t nCheck = ((firstVa >> 21) == (lastVa >> 21)) ? 1u : 2u;
    for (uint32_t c = 0u; c < nCheck; ++c) {
        const uint64_t cv = checkVas[c];
        const uint64_t slotStart = cv & ~(kHuge2mBytes - 1ull);
        const uint64_t slotEnd   = slotStart + kHuge2mBytes;
        const bool coversWhole = (va <= slotStart) && (va + pages * kPage >= slotEnd);
        if (coversWhole) continue;
        const uint64_t e2 = mem.rd(rootPa, idx_pdb2(cv));
        if (!entry_valid(e2) || entry_is_leaf(e2)) continue;
        const uint64_t e1 = mem.rd(entry_pa(e2), idx_pdb1(cv));
        if (!entry_valid(e1) || entry_is_leaf(e1)) continue;
        const uint64_t pdb0 = entry_pa(e1);
        const uint32_t i0 = idx_pdb0(cv);
        const uint64_t e0 = mem.rd(pdb0, i0);
        if (entry_is_huge2m(e0)) {
            if (pt_split_huge2m(pdb0, i0, e0, mem, undo, undoN, 2u) == 0ull) {
                pt_apply_split_undo(mem, undo, undoN);
                mem.rollback(snap, rootPa, va, pages);
                return kNoMemory;
            }
        }
    }

    // Pass 2: clear every full huge slot or 4 KiB leaf in [va, va + pages * kPage).
    pt_unmap(rootPa, va, pages, mem);
    return kOk;
}

template <class Mem>
inline uint32_t pt_map(uint64_t rootPa, uint64_t va, uint64_t pages,
                       uint64_t basePa, uint64_t flags, Mem &mem, bool huge2m = false) {
    if (rootPa == 0ull || pages == 0ull) return kBadArg;
    if (!pa_encodable(basePa) || ((basePa + (pages - 1ull) * kPage) & ~kPtePaMask) != 0ull) {
        return kBadArg;
    }
    if (basePa > ~0ull - (pages - 1ull) * kPage) return kBadArg;

    // Pass 1: ensure all required directories/PTBs exist BEFORE writing any leaf.
    for (uint64_t p = 0ull; p < pages;) {
        const uint64_t v   = va + p * kPage;
        const uint64_t pa  = basePa + p * kPage;
        const uint64_t rem = pages - p;
        const uint32_t iPtb = idx_ptb(v);
        const uint64_t run = (512ull - iPtb) < rem ? (512ull - iPtb) : rem;

        const uint64_t pdb1 = pt_ensure_child(rootPa, idx_pdb2(v), mem);
        if (pdb1 == 0ull) return kNoMemory;
        const uint64_t pdb0 = pt_ensure_child(pdb1, idx_pdb1(v), mem);
        if (pdb0 == 0ull) return kNoMemory;
        const uint32_t i0 = idx_pdb0(v);
        const uint64_t e0 = mem.rd(pdb0, i0);
        const bool canHuge = huge2m && iPtb == 0u && run == kHuge2mPages &&
                             ((pa & (kHuge2mBytes - 1ull)) == 0ull) &&
                             (e0 == 0ull || entry_is_huge2m(e0));
        if (!canHuge) {
            if (entry_is_huge2m(e0)) return kBadArg;
            if (pt_ensure_child(pdb0, i0, mem) == 0ull) return kNoMemory;
        }
        p += run;
    }

    // Pass 2: write leaves.
    for (uint64_t p = 0ull; p < pages;) {
        const uint64_t v   = va + p * kPage;
        const uint64_t pa  = basePa + p * kPage;
        const uint64_t rem = pages - p;
        const uint32_t iPtb = idx_ptb(v);
        const uint64_t run = (512ull - iPtb) < rem ? (512ull - iPtb) : rem;

        const uint64_t pdb1 = entry_pa(mem.rd(rootPa, idx_pdb2(v)));
        const uint64_t pdb0 = entry_pa(mem.rd(pdb1, idx_pdb1(v)));
        const uint32_t i0 = idx_pdb0(v);
        const uint64_t e0 = mem.rd(pdb0, i0);
        const bool canHuge = huge2m && iPtb == 0u && run == kHuge2mPages &&
                             ((pa & (kHuge2mBytes - 1ull)) == 0ull) &&
                             (e0 == 0ull || entry_is_huge2m(e0) || pt_retire_empty(mem, entry_pa(e0), 0));
        if (canHuge) {
            mem.wr(pdb0, i0, pte_encode_huge2m(pa, flags));
        } else {
            const uint64_t ptb = entry_pa(e0);
            for (uint64_t k = 0ull; k < run; ++k) {
                mem.wr(ptb, iPtb + static_cast<uint32_t>(k), pte_encode(pa + k * kPage, flags));
            }
        }
        p += run;
    }
    return kOk;
}

template <class Mem>
inline uint32_t pt_map_tx(uint64_t rootPa, uint64_t vaCanon, uint64_t pages,
                          uint64_t basePa, uint64_t flags, Mem &mem, bool huge2m = false) {
    if (rootPa == 0ull || pt_va_precheck(vaCanon, pages) != kOk) return kBadArg;
    if (!pa_encodable(basePa) || basePa > ~0ull - (pages - 1ull) * kPage ||
        !pa_encodable(basePa + (pages - 1ull) * kPage)) {
        return kBadArg;
    }
    const auto snap = mem.snapshot();
    const uint32_t rc = pt_map(rootPa, vaCanon, pages, basePa, flags, mem, huge2m);
    if (rc != kOk) {
        pt_unmap(rootPa, vaCanon, pages, mem);
        mem.rollback(snap, rootPa, vaCanon, pages);
    }
    return rc;
}

template <class Mem>
inline uint32_t pt_replace_tx(uint64_t rootPa, uint64_t vaCanon, uint64_t pages,
                              uint64_t basePa, uint64_t flags, Mem &mem, bool huge2m = false) {
    if (rootPa == 0ull || pt_va_precheck(vaCanon, pages) != kOk) return kBadArg;
    if (!pa_encodable(basePa) || basePa > ~0ull - (pages - 1ull) * kPage ||
        !pa_encodable(basePa + (pages - 1ull) * kPage)) {
        return kBadArg;
    }
    const auto snap = mem.snapshot();
    SplitUndo undo[2] {};
    uint32_t undoN = 0u;

    // Pass 1: allocate all directories/PTBs and split any partially overlapped 2 MiB huge pages
    // BEFORE overwriting any existing leaf, so OOM preserves every prior mapping bit-for-bit.
    for (uint64_t p = 0ull; p < pages;) {
        const uint64_t v    = vaCanon + p * kPage;
        const uint64_t pa   = basePa + p * kPage;
        const uint64_t rem  = pages - p;
        const uint32_t iPtb = idx_ptb(v);
        const uint64_t run  = (512ull - iPtb) < rem ? (512ull - iPtb) : rem;

        const uint64_t pdb1 = pt_ensure_child(rootPa, idx_pdb2(v), mem);
        if (pdb1 == 0ull) { pt_apply_split_undo(mem, undo, undoN); mem.rollback(snap, rootPa, vaCanon, pages); return kNoMemory; }
        const uint64_t pdb0 = pt_ensure_child(pdb1, idx_pdb1(v), mem);
        if (pdb0 == 0ull) { pt_apply_split_undo(mem, undo, undoN); mem.rollback(snap, rootPa, vaCanon, pages); return kNoMemory; }
        const uint32_t i0 = idx_pdb0(v);
        const uint64_t e0 = mem.rd(pdb0, i0);
        const bool canHuge = huge2m && iPtb == 0u && run == kHuge2mPages &&
                             ((pa & (kHuge2mBytes - 1ull)) == 0ull) &&
                             (e0 == 0ull || entry_is_huge2m(e0));
        if (!canHuge) {
            if (entry_is_huge2m(e0)) {
                if (pt_split_huge2m(pdb0, i0, e0, mem, undo, undoN, 2u) == 0ull) {
                    pt_apply_split_undo(mem, undo, undoN);
                    mem.rollback(snap, rootPa, vaCanon, pages);
                    return kNoMemory;
                }
            } else if (pt_ensure_child(pdb0, i0, mem) == 0ull) {
                pt_apply_split_undo(mem, undo, undoN);
                mem.rollback(snap, rootPa, vaCanon, pages);
                return kNoMemory;
            }
        }
        p += run;
    }

    // Pass 2: commit all leaves (cannot fail).
    for (uint64_t p = 0ull; p < pages;) {
        const uint64_t v    = vaCanon + p * kPage;
        const uint64_t pa   = basePa + p * kPage;
        const uint64_t rem  = pages - p;
        const uint32_t iPtb = idx_ptb(v);
        const uint64_t run  = (512ull - iPtb) < rem ? (512ull - iPtb) : rem;

        const uint64_t pdb1 = entry_pa(mem.rd(rootPa, idx_pdb2(v)));
        const uint64_t pdb0 = entry_pa(mem.rd(pdb1, idx_pdb1(v)));
        const uint32_t i0 = idx_pdb0(v);
        const uint64_t e0 = mem.rd(pdb0, i0);
        const bool canHuge = huge2m && iPtb == 0u && run == kHuge2mPages &&
                             ((pa & (kHuge2mBytes - 1ull)) == 0ull) &&
                             (e0 == 0ull || entry_is_huge2m(e0) || pt_retire_empty(mem, entry_pa(e0), 0));
        if (canHuge) {
            mem.wr(pdb0, i0, pte_encode_huge2m(pa, flags));
        } else {
            const uint64_t ptb = entry_pa(e0);
            for (uint64_t k = 0ull; k < run; ++k) {
                mem.wr(ptb, iPtb + static_cast<uint32_t>(k), pte_encode(pa + k * kPage, flags));
            }
        }
        p += run;
    }
    return kOk;
}

template <class Mem>
inline uint32_t pt_fill_tx(uint64_t rootPa, uint64_t vaCanon, uint64_t pages,
                           uint64_t leafWord, Mem &mem) {
    if (rootPa == 0ull || pt_va_precheck(vaCanon, pages) != kOk) return kBadArg;
    const auto snap = mem.snapshot();
    SplitUndo undo[2] {};
    uint32_t undoN = 0u;

    for (uint64_t p = 0ull; p < pages;) {
        const uint64_t v    = vaCanon + p * kPage;
        const uint64_t rem  = pages - p;
        const uint32_t iPtb = idx_ptb(v);
        const uint64_t run  = (512ull - iPtb) < rem ? (512ull - iPtb) : rem;

        const uint64_t pdb1 = pt_ensure_child(rootPa, idx_pdb2(v), mem);
        if (pdb1 == 0ull) { pt_apply_split_undo(mem, undo, undoN); mem.rollback(snap, rootPa, vaCanon, pages); return kNoMemory; }
        const uint64_t pdb0 = pt_ensure_child(pdb1, idx_pdb1(v), mem);
        if (pdb0 == 0ull) { pt_apply_split_undo(mem, undo, undoN); mem.rollback(snap, rootPa, vaCanon, pages); return kNoMemory; }
        const uint32_t i0 = idx_pdb0(v);
        const uint64_t e0 = mem.rd(pdb0, i0);
        if (entry_is_huge2m(e0)) {
            if (pt_split_huge2m(pdb0, i0, e0, mem, undo, undoN, 2u) == 0ull) {
                pt_apply_split_undo(mem, undo, undoN);
                mem.rollback(snap, rootPa, vaCanon, pages);
                return kNoMemory;
            }
        } else if (pt_ensure_child(pdb0, i0, mem) == 0ull) {
            pt_apply_split_undo(mem, undo, undoN);
            mem.rollback(snap, rootPa, vaCanon, pages);
            return kNoMemory;
        }
        p += run;
    }

    for (uint64_t p = 0ull; p < pages;) {
        const uint64_t v    = vaCanon + p * kPage;
        const uint64_t rem  = pages - p;
        const uint32_t iPtb = idx_ptb(v);
        const uint64_t run  = (512ull - iPtb) < rem ? (512ull - iPtb) : rem;
        const uint64_t pdb1 = entry_pa(mem.rd(rootPa, idx_pdb2(v)));
        const uint64_t pdb0 = entry_pa(mem.rd(pdb1, idx_pdb1(v)));
        const uint64_t ptb  = entry_pa(mem.rd(pdb0, idx_pdb0(v)));
        for (uint64_t k = 0ull; k < run; ++k) mem.wr(ptb, iPtb + static_cast<uint32_t>(k), leafWord);
        p += run;
    }
    return kOk;
}

// ---- Command-submission parsing --------------------------------------------
struct CsView {
    uint32_t ctx;
    uint32_t nIbs;
    uint32_t flags;
    uint32_t fenceHandle;
    uint32_t fenceOffset;
    uint32_t ipType;
    uint32_t badIb;
};

inline void cs_ib(const void *buf, uint32_t idx, uint64_t *vaOut, uint32_t *bytesOut) {
    const uint8_t *p = static_cast<const uint8_t *>(buf) + sizeof(rdna4n_cs_in) + static_cast<size_t>(idx) * sizeof(rdna4n_cs_ib);
    rdna4n_cs_ib rec {};
    memcpy(&rec, p, sizeof(rec));
    if (vaOut) *vaOut = rec.va_start;
    if (bytesOut) *bytesOut = rec.ib_bytes;
}

inline uint32_t cs_parse(const void *buf, uint32_t bytes, CsView *out,
                         bool allowCompute = false, bool allowVcn = false,
                         bool allowJpeg = false) {
    if (out == nullptr) return kBadArg;
    *out = CsView{};
    if (buf == nullptr || bytes < sizeof(rdna4n_cs_in)) return kBadArg;
    rdna4n_cs_in hdr {};
    memcpy(&hdr, buf, sizeof(hdr));
    if (hdr.abi != RDNA4N_ABI_VERSION) return kBadArg;
    if (hdr.num_ibs == 0u || hdr.num_ibs > RDNA4N_MAX_IBS) return kBadArg;
    const uint64_t need = sizeof(rdna4n_cs_in) + static_cast<uint64_t>(hdr.num_ibs) * sizeof(rdna4n_cs_ib);
    if (bytes != need) return kBadArg;
    if (hdr.reserved != 0ull) return kBadArg;
    if ((hdr.flags & ~RDNA4N_CS_HAS_FENCE) != 0u) return kBadArg;
    if ((hdr.flags & RDNA4N_CS_HAS_FENCE) != 0u && (hdr.fence_offset & 7u) != 0u) return kBadArg;

    const uint32_t acceptedIbFlags =
        RDNA4N_IB_FLAG_PREAMBLE | RDNA4N_IB_FLAG_PREEMPT | RDNA4N_IB_FLAG_TC_WB_NOT_INVALIDATE;
    const uint32_t unsupportedIbFlags =
        (1u << 0) | (1u << 4) | (1u << 5) | (1u << 6);

    uint32_t batchIp = 0xFFFFFFFFu;
    const uint8_t *base = static_cast<const uint8_t *>(buf) + sizeof(rdna4n_cs_in);
    for (uint32_t i = 0u; i < hdr.num_ibs; ++i) {
        rdna4n_cs_ib rec {};
        memcpy(&rec, base + static_cast<size_t>(i) * sizeof(rec), sizeof(rec));
        out->badIb = i;
        if (rec._pad != 0u) return kBadArg;
        if ((rec.flags & unsupportedIbFlags) != 0u) return kUnsupported;
        if ((rec.flags & ~acceptedIbFlags) != 0u) return kBadArg;
        if (rec.ib_bytes == 0u || (rec.ib_bytes & 3u) != 0u || (rec.ib_bytes >> 2) > 0xFFFFFu) return kBadArg;
        if (!va_is_canonical(rec.va_start) || (rec.va_start & 3ull) != 0ull) return kBadArg;
        if (rec.ip_instance != 0u || rec.ring != 0u) return kBadArg;
        const bool ipOk = (rec.ip_type == RDNA4N_HW_IP_GFX) ||
                          (allowCompute && rec.ip_type == RDNA4N_HW_IP_COMPUTE) ||
                          (allowVcn && rec.ip_type == RDNA4N_HW_IP_VCN_UNIFIED) ||
                          (allowJpeg && rec.ip_type == RDNA4N_HW_IP_VCN_JPEG);
        if (!ipOk) return kBadArg;
        if (batchIp == 0xFFFFFFFFu) batchIp = rec.ip_type;
        else if (rec.ip_type != batchIp) return kBadArg;
    }

    out->ctx         = hdr.ctx_id;
    out->nIbs        = hdr.num_ibs;
    out->flags       = hdr.flags;
    out->fenceHandle = hdr.fence_handle;
    out->fenceOffset = hdr.fence_offset;
    out->ipType      = batchIp;
    out->badIb       = 0u;
    return kOk;
}

constexpr bool cs_fence_in_bo(uint32_t fenceOffset, uint64_t boSize) {
    return (fenceOffset & 7u) == 0u &&
           boSize >= 8ull &&
           static_cast<uint64_t>(fenceOffset) <= boSize - 8ull;
}

// ReadRegs allowlist: GRBM / GC clock/status read-only window 0x263e..0x2641.
constexpr bool regs_allowed(uint64_t off, uint64_t count) {
    return count >= 1ull && count <= 4ull &&
           off >= 0x263eull && off <= 0x2641ull &&
           count <= (0x2642ull - off);
}

// ---- Ring arithmetic & PM4 submit packet builders --------------------------
constexpr uint32_t ring_free(uint32_t rptr, uint32_t wptr, uint32_t mask) {
    return (rptr - wptr - 1u) & mask;
}
constexpr uint32_t ring_idx(uint64_t wc, uint32_t mask) {
    return static_cast<uint32_t>(wc) & mask;
}
constexpr uint32_t ring_free64(uint32_t rptr, uint64_t wc, uint32_t mask) {
    return ring_free(rptr, ring_idx(wc, mask), mask);
}
constexpr bool ring_has_space(uint32_t freeDw, uint32_t needDw) {
    return needDw > 0u && needDw <= 0xFFFFu &&
           static_cast<uint64_t>(freeDw) >= static_cast<uint64_t>(needDw) + kRingSlackDwords;
}
constexpr uint32_t ring_advance(uint32_t wptr, uint32_t n, uint32_t mask) {
    return (wptr + n) & mask;
}

constexpr uint32_t submit_dwords(uint32_t nIbs, bool hasFence) {
    return 3u + 4u * nIbs + (hasFence ? 8u : 0u) + 8u;
}
constexpr uint32_t compute_submit_dwords(uint32_t nIbs, bool hasFence) {
    return 4u * nIbs + (hasFence ? 8u : 0u) + 8u;
}

inline uint32_t build_submit(uint32_t *out, uint32_t cap,
                             const uint64_t *ibVa, const uint32_t *ibBytes, uint32_t nIbs,
                             uint32_t vmid, bool hasFence, uint64_t fenceAddr,
                             uint64_t seqAddr, uint64_t seq) {
    if (out == nullptr || ibVa == nullptr || ibBytes == nullptr) return 0u;
    if (nIbs == 0u || nIbs > RDNA4N_MAX_IBS || !vmid_ok(vmid)) return 0u;
    if ((seqAddr & 7ull) != 0ull) return 0u;
    if (hasFence && (fenceAddr & 7ull) != 0ull) return 0u;
    const uint32_t need = submit_dwords(nIbs, hasFence);
    if (cap < need) return 0u;

    uint32_t k = 0u;
    // 1. CONTEXT_CONTROL (load_enable=1, shadow_enable=0)
    out[k++] = amdgpu::cp_p3(amdgpu::kP3_CONTEXT_CONTROL, 1u);
    out[k++] = 0x80000000u;
    out[k++] = 0u;

    // 2. INDIRECT_BUFFER per IB (canonical VA, dwords | vmid<<24)
    for (uint32_t i = 0u; i < nIbs; ++i) {
        out[k++] = amdgpu::cp_p3(amdgpu::kP3_INDIRECT_BUFFER, 2u);
        out[k++] = static_cast<uint32_t>(ibVa[i] & 0xFFFFFFFFull);
        out[k++] = static_cast<uint32_t>(ibVa[i] >> 32);
        out[k++] = (ibBytes[i] >> 2) | (vmid << 24);
    }

    const uint32_t rmHdr = amdgpu::cp_p3(amdgpu::kP3_RELEASE_MEM, 6u);
    const uint32_t rmDw1 = amdgpu::pm4_release_mem_dw1();
    const uint32_t rmDw2 = amdgpu::pm4_release_mem_dw2(amdgpu::kPM4RMDataSel64, amdgpu::kPM4RMIntSelNone);

    // 3. Optional user fence (precedes kernel seqno so retired seqno implies fence landed)
    if (hasFence) {
        out[k++] = rmHdr;
        out[k++] = rmDw1;
        out[k++] = rmDw2;
        out[k++] = static_cast<uint32_t>(fenceAddr & 0xFFFFFFF8ull);
        out[k++] = static_cast<uint32_t>(fenceAddr >> 32);
        out[k++] = static_cast<uint32_t>(seq & 0xFFFFFFFFull);
        out[k++] = static_cast<uint32_t>(seq >> 32);
        out[k++] = 0u;
    }

    // 4. Kernel seqno RELEASE_MEM
    out[k++] = rmHdr;
    out[k++] = rmDw1;
    out[k++] = rmDw2;
    out[k++] = static_cast<uint32_t>(seqAddr & 0xFFFFFFF8ull);
    out[k++] = static_cast<uint32_t>(seqAddr >> 32);
    out[k++] = static_cast<uint32_t>(seq & 0xFFFFFFFFull);
    out[k++] = static_cast<uint32_t>(seq >> 32);
    out[k++] = 0u;
    return k;
}

inline uint32_t build_compute_submit(uint32_t *out, uint32_t cap,
                                     const uint64_t *ibVa, const uint32_t *ibBytes, uint32_t nIbs,
                                     uint32_t vmid, bool hasFence,
                                     uint64_t fenceAddr, uint64_t fenceVal,
                                     uint64_t seqAddr, uint64_t rawSeq) {
    if (out == nullptr || ibVa == nullptr || ibBytes == nullptr) return 0u;
    if (nIbs == 0u || nIbs > RDNA4N_MAX_IBS || !vmid_ok(vmid)) return 0u;
    if ((seqAddr & 7ull) != 0ull) return 0u;
    if (hasFence && (fenceAddr & 7ull) != 0ull) return 0u;
    const uint32_t need = compute_submit_dwords(nIbs, hasFence);
    if (cap < need) return 0u;

    uint32_t k = 0u;
    // MEC compute rings omit CONTEXT_CONTROL and set INDIRECT_BUFFER_VALID on IB DW3.
    for (uint32_t i = 0u; i < nIbs; ++i) {
        out[k++] = amdgpu::cp_p3(amdgpu::kP3_INDIRECT_BUFFER, 2u);
        out[k++] = static_cast<uint32_t>(ibVa[i] & 0xFFFFFFFFull);
        out[k++] = static_cast<uint32_t>(ibVa[i] >> 32);
        out[k++] = amdgpu::kP3_INDIRECT_BUFFER_VALID | (ibBytes[i] >> 2) | (vmid << 24);
    }

    const uint32_t rmHdr = amdgpu::cp_p3(amdgpu::kP3_RELEASE_MEM, 6u);
    const uint32_t rmDw1 = amdgpu::pm4_release_mem_dw1();
    const uint32_t rmDw2 = amdgpu::pm4_release_mem_dw2(amdgpu::kPM4RMDataSel64, amdgpu::kPM4RMIntSelNone);

    if (hasFence) {
        out[k++] = rmHdr;
        out[k++] = rmDw1;
        out[k++] = rmDw2;
        out[k++] = static_cast<uint32_t>(fenceAddr & 0xFFFFFFF8ull);
        out[k++] = static_cast<uint32_t>(fenceAddr >> 32);
        out[k++] = static_cast<uint32_t>(fenceVal & 0xFFFFFFFFull);
        out[k++] = static_cast<uint32_t>(fenceVal >> 32);
        out[k++] = 0u;
    }

    out[k++] = rmHdr;
    out[k++] = rmDw1;
    out[k++] = rmDw2;
    out[k++] = static_cast<uint32_t>(seqAddr & 0xFFFFFFF8ull);
    out[k++] = static_cast<uint32_t>(seqAddr >> 32);
    out[k++] = static_cast<uint32_t>(rawSeq & 0xFFFFFFFFull);
    out[k++] = static_cast<uint32_t>(rawSeq >> 32);
    out[k++] = 0u;
    return k;
}

// ---- User-fence GART window picker -----------------------------------------
struct FenceSlot {
    uint32_t handle;
    uint32_t pageIdx;
    uint8_t  used;
};

inline int fence_slot_pick(const FenceSlot *slots, uint32_t cap,
                           uint32_t handle, uint32_t pageIdx, bool *isNew) {
    if (isNew) *isNew = false;
    int firstFree = -1;
    for (uint32_t i = 0u; i < cap; ++i) {
        if (slots[i].used != 0u) {
            if (slots[i].handle == handle && slots[i].pageIdx == pageIdx) {
                return static_cast<int>(i);
            }
        } else if (firstFree < 0) {
            firstFree = static_cast<int>(i);
        }
    }
    if (firstFree >= 0 && isNew) *isNew = true;
    return firstFree;
}

constexpr uint64_t fence_addr_vram(uint64_t boMc, uint32_t offset) {
    return boMc + static_cast<uint64_t>(offset);
}

constexpr uint64_t fence_addr_gtt(uint64_t windowMc, uint32_t slot, uint32_t offset) {
    return windowMc + static_cast<uint64_t>(slot) * kPage + (offset & (kPage - 1u));
}

// ---- Hang detection & wait resolution --------------------------------------
struct Hang {
    uint64_t lastRetired;
    uint64_t tProgress;
    bool     hung;
};

inline void hang_kick(Hang &h, uint64_t retired, uint64_t emittedBefore, uint64_t nowNs) {
    if (retired >= emittedBefore) {
        h.lastRetired = retired;
        h.tProgress   = nowNs;
    }
}

inline void hang_note(Hang &h, uint64_t retired, uint64_t emitted, uint64_t nowNs) {
    if (retired >= emitted || retired > h.lastRetired) {
        h.lastRetired = retired;
        h.tProgress   = nowNs;
    }
}

constexpr uint64_t compute_hang_ns(bool present, uint32_t msArg) {
    if (!present) return kComputeHangNs;
    uint64_t ms = static_cast<uint64_t>(msArg);
    if (ms < kComputeHangMinMs) ms = kComputeHangMinMs;
    if (ms > kComputeHangMaxMs) ms = kComputeHangMaxMs;
    return ms * 1000000ull;
}

// KGQ and any KCQ backlog involving WindowServer keep the 2 s hang threshold so
// desktop compositing is never blocked; non-WS KCQ single-op compute uses the
// longer compute threshold (default 30 s, tunable via garnet-compute-hang-ms).
constexpr uint64_t ring_hang_threshold_ns(bool isCompute, bool wsPending,
                                          uint64_t computeHangNs = kComputeHangNs) {
    if (!isCompute || wsPending) return kHangNs;
    return computeHangNs >= kHangNs ? computeHangNs : kHangNs;
}

// A ring that completes nothing while other queues still have compute work outstanding is waiting for
// shader slots, not hung: one long dispatch can hold every slot. Give it the compute threshold.
constexpr uint64_t shared_hang_threshold_ns(uint64_t ownNs, bool otherComputePending,
                                            uint64_t computeHangNs = kComputeHangNs) {
    return (otherComputePending && computeHangNs > ownNs) ? computeHangNs : ownNs;
}

constexpr bool hang_expired(const Hang &h, uint64_t retired, uint64_t emitted,
                            uint64_t nowNs, uint64_t threshNs = kHangNs) {
    if (h.hung || h.tProgress == 0ull || retired >= emitted) return false;
    return nowNs >= h.tProgress && (nowNs - h.tProgress) >= threshNs;
}

inline bool hang_detect(Hang &h, uint64_t retired, uint64_t emitted,
                        uint64_t nowNs, uint64_t threshNs = kHangNs) {
    if (h.hung) return false;
    if (retired >= emitted) {
        h.lastRetired = retired;
        h.tProgress   = nowNs;
        return false;
    }
    if (h.tProgress == 0ull || retired > h.lastRetired) {
        h.lastRetired = retired;
        h.tProgress   = nowNs;
        return false;
    }
    if (nowNs >= h.tProgress && (nowNs - h.tProgress) >= threshNs) {
        h.hung = true;
        return true;
    }
    return false;
}

inline bool hang_latch_wait(Hang &h) {
    if (h.hung) return false;
    h.hung = true;
    return true;
}

// A wait that reached its 2 s slice cap: true only when the ring completed
// nothing for threshNs (2 s on KGQ/WS, 30 s default on non-WS KCQ).
// A ring that is still finishing jobs is busy, not hung, and must not be reset.
inline bool wait_cap_stalled(Hang &h, uint64_t retired, uint64_t emitted,
                             uint64_t nowNs, uint64_t threshNs = kHangNs) {
    if (h.tProgress == 0ull) h.tProgress = nowNs;
    hang_note(h, retired, emitted, nowNs);
    return retired < emitted && (h.hung || hang_expired(h, retired, emitted, nowNs, threshNs));
}

// Longest time a free, unmap, close or suspend keeps waiting for a ring that makes progress.
constexpr uint64_t kBusyDrainCapNs = 30000000000ull;

// With the longer wait turned off (garnet-busy-drain=0) callers give up after one capped wait.
constexpr uint64_t busy_drain_deadline(bool enabled, uint64_t nowNs) {
    return enabled ? nowNs + kBusyDrainCapNs : 0ull;
}

constexpr bool busy_drain_continues(uint64_t retired, uint64_t target, bool mayWait,
                                    uint64_t nowNs, uint64_t deadlineNs) {
    return mayWait && retired < target && nowNs < deadlineNs;
}

constexpr uint32_t hang_rc(bool alreadyHung, bool detectedNow) {
    if (alreadyHung) return kAborted;
    return detectedNow ? kTimeout : kOk;
}

inline uint32_t wait_resolve(uint64_t target, uint64_t emitted, uint64_t *out) {
    if (out == nullptr) return kBadArg;
    if (target == RDNA4N_SEQ_LAST) { *out = emitted; return kOk; }
    if (target > emitted) return kBadArg;
    *out = target;
    return kOk;
}

constexpr uint64_t wait_timeout_ns(uint64_t reqNs) {
    return reqNs < kWaitCapNs ? reqNs : kWaitCapNs;
}

constexpr uint64_t retired_clamped(uint64_t sample, uint64_t emitted) {
    return sample <= emitted ? sample : emitted;
}

} } // namespace rdna4native::s1c
