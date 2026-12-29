// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// gpuvm_shadow_test.cpp: Differential ASan+UBSan verification of Host-RAM
// GPUVM page-table shadow (PtShadowPool + production PtMem extracted via
// test-native-ptmem-production.py).

#include "garnet_version_check.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "GarnetNativeABI.h"
#include "amd/garnet_multisession_pure.h"
#include "amd/garnet_submit_pure.h"
#include "amd/native_hostimport_pure.h"

using namespace rdna4native;
using namespace rdna4native::s1c;

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::printf("FAIL: %s\n", what);
    }
}

void expect_u(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %#llx want %#llx\n",
                    what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

} // namespace

namespace amdgpu {

constexpr uint32_t kArenaBlocks     = static_cast<uint32_t>(kPtCap / 16384u);
constexpr uint32_t kArenaBlockBytes = 16384u;
constexpr uint32_t kArenaReserve    = kArenaBlocks * rdna4native::g2::kHwVmids;

struct DeviceContext {
    size_t   bar0Size      = 0;
    uint64_t vramLimit     = 0;
    uint64_t vramSizeBytes = 0;
};

static inline uint64_t bar0_cpu_bound(const DeviceContext &ctx) {
    uint64_t cap = static_cast<uint64_t>(ctx.bar0Size);
    if (ctx.vramLimit != 0ull && ctx.vramLimit < cap) cap = ctx.vramLimit;
    if (ctx.vramSizeBytes != 0ull && ctx.vramSizeBytes < cap) cap = ctx.vramSizeBytes;
    return cap;
}

static inline bool bar0_range_ok(const DeviceContext &ctx, uint64_t offset, uint64_t bytes) {
    const uint64_t bound = bar0_cpu_bound(ctx);
    return offset <= bound && bytes <= bound - offset;
}

struct VRAMAllocation {
    uint64_t gpu_va    = 0;
    void    *cpu_ptr   = nullptr;
    uint64_t size      = 0;
    uint64_t alignment = 0;
};

struct VRAMBumpAllocator {
    uint64_t total     = 0;
    uint64_t freeBytes = 0;
    uint64_t nextVa    = 0x4000;

    uint64_t size() const { return total; }
    uint64_t bytes_free() const { return freeBytes; }

    bool alloc(uint64_t bytes, uint64_t align, VRAMAllocation *out) {
        if (out == nullptr || bytes == 0ull) return false;
        const uint64_t va = (nextVa + align - 1ull) & ~(align - 1ull);
        if (bytes > freeBytes) return false;
        freeBytes -= bytes;
        nextVa = va + bytes;
        out->gpu_va = 0x80000000ull + va;
        out->cpu_ptr = nullptr;
        out->size = bytes;
        out->alignment = align;
        return out->gpu_va != 0ull;
    }

    void free(const VRAMAllocation &a) { freeBytes += a.size; }
};

struct GMCContext {
    VRAMBumpAllocator vram_alloc;
    uint64_t vram_start       = 0x80000000ull;
    uint64_t vram_base_offset = 0x100000000ull;
};

struct BringupContext {
    GMCContext     gmc;
    DeviceContext *dev = nullptr;
};

struct Session {
    uint16_t blk[kArenaBlocks] = {};
    uint32_t nblk              = 0;
    uint32_t pagesInBlk        = 4u;
    uint32_t ptPages           = 0;
    uint64_t ptSpare[rdna4native::s1c::kPtSpareMax] = {};
    uint32_t nPtSpare = 0;
    uint32_t nPtRetired = 0;
    uint64_t rootPa            = 0;
};

static VRAMAllocation             gPt[kArenaReserve];
static uint16_t                   gPtFree[kArenaReserve];
static uint32_t                   gPtN = 0, gPtFreeN = 0;
static BringupContext            *gCtx = nullptr;
static std::map<uint64_t, uint64_t> gBarMem;
static BringupContext             gCtxStore;
static DeviceContext              gDevStore;
static uint64_t                   gBarReads = 0;
[[maybe_unused]] static uint64_t  gBarWrites = 0;
[[maybe_unused]] static uint64_t  gStoreFences = 0;

static inline uint64_t pa_of_mc(uint64_t mc) {
    return gCtx->gmc.vram_base_offset + (mc - gCtx->gmc.vram_start);
}

static inline uint64_t RBAR0_64(const DeviceContext &ctx, uint64_t byteOffset) {
    ++gBarReads;
    if (!bar0_range_ok(ctx, byteOffset, 8ull)) return ~0ULL;
    auto it = gBarMem.find(byteOffset);
    return it == gBarMem.end() ? 0ull : it->second;
}

static inline void storeFence() { ++gStoreFences; }

static inline void WBAR0_64_WC(const DeviceContext &ctx, uint64_t byteOffset, uint64_t value) {
    ++gBarWrites;
    if (!bar0_range_ok(ctx, byteOffset, 8ull)) return;
    gBarMem[byteOffset] = value;
}

static inline void bar0_memset_vram(const DeviceContext &ctx, uint64_t vramByteOffset,
                                    uint32_t pattern, uint64_t sizeBytes) {
    if (!bar0_range_ok(ctx, vramByteOffset, sizeBytes)) return;
    const uint64_t pat64 = (static_cast<uint64_t>(pattern) << 32) | pattern;
    for (uint64_t o = 0; o < sizeBytes; o += 8ull) {
        gBarMem[vramByteOffset + o] = pat64;
    }
}

static inline void telemetry_v2_sync_vram(const BringupContext *) {}

using namespace rdna4native;
using namespace rdna4native::s1c;
#include "native_ptmem_actual.inc"

static void env_reset(uint64_t visTotal, uint64_t visFree) {
    gBarMem.clear();
    gBarReads = 0;
    gBarWrites = 0;
    gStoreFences = 0;
    gCtxStore.gmc.vram_alloc.total = visTotal;
    gCtxStore.gmc.vram_alloc.freeBytes = visFree;
    gCtxStore.gmc.vram_alloc.nextVa = 0x4000;
    gCtxStore.gmc.vram_start = 0x80000000ull;
    gCtxStore.gmc.vram_base_offset = 0x100000000ull;
    gDevStore.bar0Size = static_cast<size_t>(1ull << 32);
    gDevStore.vramLimit = 0;
    gDevStore.vramSizeBytes = 0;
    gCtxStore.dev = &gDevStore;
    gCtx = &gCtxStore;
    gPtN = 0;
    gPtFreeN = 0;
    std::memset(gPt, 0, sizeof(gPt));
    std::memset(gPtFree, 0, sizeof(gPtFree));
}

} // namespace amdgpu

namespace {

// Direct-VRAM reference page-table model (zero shadow, pure host map) for differential tests.
struct RefMem {
    std::map<uint64_t, std::array<uint64_t, 512>> t;
    uint64_t next = 0x200000000ull;
    uint32_t budget = 100000u;
    uint32_t allocs = 0u;

    struct Snap { uint32_t allocs; uint64_t next; };
    Snap snapshot() const { return Snap{ allocs, next }; }

    uint64_t rd(uint64_t pa, uint32_t idx) const {
        auto it = t.find(pa);
        return it == t.end() ? 0ull : it->second[idx];
    }

    void wr(uint64_t pa, uint32_t idx, uint64_t v) { t[pa][idx] = v; }

    uint64_t alloc_page() {
        if (allocs >= budget) return 0ull;
        ++allocs;
        const uint64_t pa = next;
        next += kPage;
        t[pa].fill(0ull);
        return pa;
    }

    void rollback(const Snap &s, uint64_t rootPa, uint64_t va, uint64_t pages) {
        for (uint64_t p = 0; p < pages;) {
            const uint64_t v = va + p * kPage;
            uint64_t tbl = rootPa;
            const uint32_t idx[3] = { idx_pdb2(v), idx_pdb1(v), idx_pdb0(v) };
            for (uint32_t lvl = 0; lvl < 3u; ++lvl) {
                const uint64_t e = rd(tbl, idx[lvl]);
                if (!entry_valid(e) || entry_is_leaf(e)) break;
                const uint64_t childPa = entry_pa(e);
                if (childPa >= s.next) {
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
        std::vector<uint64_t> dead;
        for (const auto &kv : t) {
            if (kv.first >= s.next) dead.push_back(kv.first);
        }
        for (uint64_t pa : dead) t.erase(pa);
        allocs = s.allocs;
        next = s.next;
    }
};

struct CountingAlloc {
    uint32_t failAfter = 0xFFFFFFFFu;
    uint32_t totalAllocs = 0u;
    uint32_t liveAllocs = 0u;
    uint32_t failedAllocs = 0u;

    static void *alloc_cb(void *ctx, size_t bytes) {
        auto *c = static_cast<CountingAlloc *>(ctx);
        if (c->totalAllocs >= c->failAfter) {
            ++c->failedAllocs;
            return nullptr;
        }
        void *p = std::malloc(bytes);
        if (p) {
            ++c->totalAllocs;
            ++c->liveAllocs;
        }
        return p;
    }

    static void free_cb(void *ctx, void *ptr, size_t) {
        auto *c = static_cast<CountingAlloc *>(ctx);
        if (ptr) {
            std::free(ptr);
            if (c->liveAllocs > 0u) --c->liveAllocs;
        }
    }

    PtShadowAllocOps ops() { return PtShadowAllocOps{ alloc_cb, free_cb, this }; }
};

uint64_t read_vram_direct(uint64_t pa) {
    const uint64_t off = pa - amdgpu::gCtx->gmc.vram_base_offset;
    auto it = amdgpu::gBarMem.find(off);
    return it == amdgpu::gBarMem.end() ? 0ull : it->second;
}

// Verify every sampled VA resolves identically between shadow-backed PtMem and direct RefMem.
void assert_trees_equal(uint64_t prodRoot, amdgpu::PtMem &pm,
                        uint64_t refRoot, RefMem &rm,
                        const std::vector<uint64_t> &probeVas,
                        const char *tag) {
    bool allMatch = true;
    for (uint64_t va : probeVas) {
        uint64_t prodLeaf = 0ull, refLeaf = 0ull;
        const uint64_t prodPa = pt_walk(prodRoot, va, pm, &prodLeaf);
        const uint64_t refPa  = pt_walk(refRoot, va, rm, &refLeaf);
        if (prodPa != refPa || prodLeaf != refLeaf) {
            allMatch = false;
            std::printf("  mismatch (%s) va=%#llx prodPa=%#llx refPa=%#llx prodLeaf=%#llx refLeaf=%#llx\n",
                        tag,
                        static_cast<unsigned long long>(va),
                        static_cast<unsigned long long>(prodPa),
                        static_cast<unsigned long long>(refPa),
                        static_cast<unsigned long long>(prodLeaf),
                        static_cast<unsigned long long>(refLeaf));
            break;
        }
    }
    expect(allMatch, tag);
}

void test_boot_policy() {
    expect(pt_shadow_boot_enabled(false, 0u), "pt-shadow default-ON when boot arg absent");
    expect(pt_shadow_boot_enabled(true, 1u), "pt-shadow enabled when garnet-pt-shadow=1");
    expect(!pt_shadow_boot_enabled(true, 0u), "pt-shadow disabled when garnet-pt-shadow=0");
}

void test_differential_zero_bar0_reads() {
    amdgpu::env_reset(256ull << 20, 256ull << 20);
    CountingAlloc alloc {};
    auto *pool = new PtShadowPool();
    pool->init(alloc.ops(), kPtShadowDefaultCapBlocks);
    pt_shadow_set_active(pool);

    amdgpu::Session s {};
    amdgpu::PtMem pm { &s };
    RefMem rm {};

    s.rootPa = pm.alloc_page();
    const uint64_t refRoot = rm.alloc_page();
    expect(s.rootPa != 0ull && refRoot != 0ull, "differential: roots allocated");

    const uint64_t lfRw  = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE, false, false, false);
    const uint64_t lfDcc = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE, false, false, true);
    const uint64_t lfSys = leaf_flags(RDNA4N_VM_PAGE_READABLE, false, true, false);

    // 1. 2 MiB huge-page mapping (8 MiB = 4 huge pages) + 64 KiB + 4 KiB + high-half canonical VA.
    const uint64_t vaHuge = 0x40000000ull;
    const uint64_t paHuge = 0x500000000ull;
    expect_u("prod 8 MiB huge map", pt_map_tx(s.rootPa, vaHuge, (8ull << 20) / kPage, paHuge, lfDcc, pm, true), kOk);
    expect_u("ref  8 MiB huge map", pt_map_tx(refRoot, vaHuge, (8ull << 20) / kPage, paHuge, lfDcc, rm, true), kOk);

    const uint64_t va64k = 0x10000000ull;
    expect_u("prod 64 KiB map", pt_map_tx(s.rootPa, va64k, 16ull, 0x600000000ull, lfRw, pm, false), kOk);
    expect_u("ref  64 KiB map", pt_map_tx(refRoot, va64k, 16ull, 0x600000000ull, lfRw, rm, false), kOk);

    const uint64_t vaHigh = 0xFFFF800020000000ull;
    const uint64_t scattered[4] = { 0x700000000ull, 0x700009000ull, 0x700020000ull, 0x700044000ull };
    expect_u("prod high-half scattered map", pt_map_pages_tx(s.rootPa, vaHigh, 4ull, scattered, lfSys, pm), kOk);
    expect_u("ref  high-half scattered map", pt_map_pages_tx(refRoot, vaHigh, 4ull, scattered, lfSys, rm), kOk);

    std::vector<uint64_t> probes = {
        vaHuge, vaHuge + 0x1000ull, vaHuge + 0x10000ull, vaHuge + 0x1ff000ull,
        vaHuge + (2ull << 20), vaHuge + (2ull << 20) + 0x10000ull,
        vaHuge + (4ull << 20) + 0x30000ull, vaHuge + (6ull << 20) + 0x1f0000ull,
        va64k, va64k + 0x7000ull, va64k + 0xf000ull, va64k + 0x10000ull,
        vaHigh, vaHigh + 0x1000ull, vaHigh + 0x2000ull, vaHigh + 0x3000ull,
    };
    assert_trees_equal(s.rootPa, pm, refRoot, rm, probes, "differential after initial maps");

    // 2. Partial unmap at 64 KiB boundary splitting 2 MiB huge pages #0 and #1.
    expect_u("prod split unmap across 2M boundary", pt_unmap_tx(s.rootPa, vaHuge + 0x10000ull, (2ull << 20) / kPage, pm), kOk);
    expect_u("ref  split unmap across 2M boundary", pt_unmap_tx(refRoot, vaHuge + 0x10000ull, (2ull << 20) / kPage, rm), kOk);
    assert_trees_equal(s.rootPa, pm, refRoot, rm, probes, "differential after 2M/64K split unmap");

    // 3. PRT sparse fill over middle of huge page #2 + replace over partial range.
    expect_u("prod PRT replace inside huge page #2", pt_fill_tx(s.rootPa, vaHuge + (4ull << 20) + 0x10000ull, 32ull, kPtePrtLeaf, pm), kOk);
    expect_u("ref  PRT replace inside huge page #2", pt_fill_tx(refRoot, vaHuge + (4ull << 20) + 0x10000ull, 32ull, kPtePrtLeaf, rm), kOk);
    assert_trees_equal(s.rootPa, pm, refRoot, rm, probes, "differential after PRT split");

    expect_u("prod replace over split + unmapped span",
             pt_replace_tx(s.rootPa, vaHuge + 0x10000ull, 64ull, 0x800000000ull, lfRw, pm, false), kOk);
    expect_u("ref  replace over split + unmapped span",
             pt_replace_tx(refRoot, vaHuge + 0x10000ull, 64ull, 0x800000000ull, lfRw, rm, false), kOk);
    assert_trees_equal(s.rootPa, pm, refRoot, rm, probes, "differential after replace");

    // 4. Verify ZERO BAR0 WC reads happened across every single operation above!
    expect_u("ZERO BAR0 reads across map/split/unmap/replace/walk", amdgpu::gBarReads, 0ull);
    expect(pool->rdHits > 0ull && pool->rdFallbacks == 0ull, "shadow served all reads with zero fallbacks");
    expect_u("Host-RAM shadow matches VRAM bit-for-bit", pool->verify_against_vram(read_vram_direct), 0ull);

    pt_shadow_set_active(nullptr);
    pool->destroy();
    expect_u("destroy frees all shadow blocks", alloc.liveAllocs, 0u);
    delete pool;
}

void test_rollback_and_quarantine_with_shadow() {
    amdgpu::env_reset(256ull << 20, 256ull << 20);
    CountingAlloc alloc {};
    auto *pool = new PtShadowPool();
    pool->init(alloc.ops(), kPtShadowDefaultCapBlocks);
    pt_shadow_set_active(pool);

    amdgpu::Session s {};
    amdgpu::PtMem pm { &s };
    s.rootPa = pm.alloc_page();
    const uint64_t lfDcc = leaf_flags(0xe, false, false, true);
    const uint64_t va = 0x40000000ull;
    const uint64_t pa = 0x500000000ull;

    // 6x 2 MiB huge pages (uses 3 PT pages in block 0, leaving 1 tail slot).
    expect_u("map 12 MiB huge", pt_map_tx(s.rootPa, va, (12ull << 20) / kPage, pa, lfDcc, pm, true), kOk);
    expect_u("3 PT pages used", s.ptPages, 3u);
    uint64_t orig[6] {};
    for (int i = 0; i < 6; ++i) pt_walk(s.rootPa, va + static_cast<uint64_t>(i) * kHuge2mBytes, pm, &orig[i]);

    // Allow only 1 new 16 KiB block (4 pages) + 1 existing tail slot = 5 pages -> 6th huge split hits OOM!
    amdgpu::gCtx->gmc.vram_alloc.freeBytes = 16384ull;
    expect_u("6-split PRT OOM rolls back", pt_fill_tx(s.rootPa, va, (12ull << 20) / kPage, kPtePrtLeaf, pm), kNoMemory);
    expect_u("nblk restored to 1", s.nblk, 1u);
    expect_u("pagesInBlk restored to 3", s.pagesInBlk, 3u);
    for (int i = 0; i < 6; ++i) {
        uint64_t got = 0ull;
        expect_u("huge page intact after shadow rollback",
                 pt_walk(s.rootPa, va + static_cast<uint64_t>(i) * kHuge2mBytes + 0x55000ull, pm, &got),
                 pa + static_cast<uint64_t>(i) * kHuge2mBytes + 0x55000ull);
        expect_u("huge leaf bit-exact after shadow rollback", got, orig[i]);
    }
    expect_u("ZERO BAR0 reads even across 5-split huge-page rollback", amdgpu::gBarReads, 0ull);
    expect_u("shadow bit-exact with VRAM after rollback", pool->verify_against_vram(read_vram_direct), 0ull);

    // Quarantine rollback must immediately release Host-RAM shadow for quarantined block.
    // Note block 1 from the rolled-back 6-split OOM above is currently sitting warm in gPtFree
    // with its shadow still live (liveBeforeQ == 2). Reusing it takes 0 new allocations, and
    // quarantining it frees its shadow back down to 1!
    amdgpu::gCtx->gmc.vram_alloc.freeBytes = 64ull << 20;
    expect(pm.alloc_page() != 0ull, "consume last tail slot of block 0");
    const amdgpu::PtSnap qSnap = pm.snapshot();
    const uint32_t liveBeforeQ = alloc.liveAllocs;
    expect_u("warm gPtFree block keeps shadow live", liveBeforeQ, 2u);
    const uint64_t qPage = pm.alloc_page();
    expect(qPage != 0ull, "reuse warm gPtFree block for quarantine test");
    expect_u("reusing warm gPtFree block performs zero extra shadow allocs", alloc.liveAllocs, liveBeforeQ);
    pm.rollback(qSnap, s.rootPa, 0x80000000ull, 1ull);
    pm.quarantine_rollback();
    expect_u("quarantine_rollback releases shadow Host RAM immediately", alloc.liveAllocs, liveBeforeQ - 1u);

    // Next fresh block (gPtFree is now empty) allocates a brand-new shadow block.
    const uint64_t freshPage = pm.alloc_page();
    expect(freshPage != 0ull && freshPage != qPage, "fresh block allocated after quarantine");
    expect_u("fresh block allocates new shadow", alloc.liveAllocs, liveBeforeQ);

    // Multi-session reuse via gPtFree must zero reused pages in both VRAM and shadow.
    const uint16_t recycledBlk = s.blk[0];
    amdgpu::gPtFree[amdgpu::gPtFreeN++] = recycledBlk;
    amdgpu::Session s2 {};
    amdgpu::PtMem pm2 { &s2 };
    const uint64_t reusedPa = pm2.alloc_page();
    expect(reusedPa == s.rootPa, "session 2 reuses recycled block 0");
    bool allZero = true;
    for (uint32_t e = 0u; e < 512u; ++e) {
        if (pm2.rd(reusedPa, e) != 0ull) allZero = false;
    }
    expect(allZero, "reused recycled page is zeroed in shadow (zero stale PTEs)");
    expect_u("ZERO BAR0 reads during recycled page check", amdgpu::gBarReads, 0ull);

    pt_shadow_set_active(nullptr);
    pool->destroy();
    expect_u("all shadow memory freed after rollback/quarantine/reuse", alloc.liveAllocs, 0u);
    delete pool;
}

void test_oom_fallback_and_cap_enforcement() {
    amdgpu::env_reset(256ull << 20, 256ull << 20);
    CountingAlloc alloc {};
    alloc.failAfter = 1u; // Only block 0 gets shadowed; block 1+ hit OOM and fall back to BAR0!
    auto *pool = new PtShadowPool();
    pool->init(alloc.ops(), 2u);
    pt_shadow_set_active(pool);

    amdgpu::Session s {};
    amdgpu::PtMem pm { &s };
    RefMem rm {};
    s.rootPa = pm.alloc_page();
    const uint64_t refRoot = rm.alloc_page();

    const uint64_t lf = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE, false, false, false);
    // Force >= 6 PT pages (> 1 block of 4 pages) by mapping 4 disjoint 2 MiB-separated 4K regions.
    std::vector<uint64_t> probes;
    for (uint32_t i = 0u; i < 6u; ++i) {
        const uint64_t va = 0x10000000ull + static_cast<uint64_t>(i) * (2ull << 20);
        const uint64_t pa = 0x900000000ull + static_cast<uint64_t>(i) * (2ull << 20);
        expect_u("OOM-fallback map prod", pt_map_tx(s.rootPa, va, 4ull, pa, lf, pm, false), kOk);
        expect_u("OOM-fallback map ref",  pt_map_tx(refRoot, va, 4ull, pa, lf, rm, false), kOk);
        probes.push_back(va);
        probes.push_back(va + 3ull * kPage);
    }

    expect(pool->allocFailures > 0ull, "OOM recorded shadow allocFailures");
    expect_u("activeBlocks strictly bounded to 1 after OOM", pool->activeBlocks, 1u);
    assert_trees_equal(s.rootPa, pm, refRoot, rm, probes, "OOM fallback matches reference bit-for-bit");
    expect(amdgpu::gBarReads > 0ull && pool->rdFallbacks > 0ull,
           "unshadowed blocks cleanly fell back to BAR0 reads");
    expect_u("shadowed subset still matches VRAM bit-for-bit", pool->verify_against_vram(read_vram_direct), 0ull);

    // Verify hard maxBlocks cap enforcement even when allocator has plenty of RAM.
    pool->destroy();
    expect_u("OOM pool destroy frees live allocs", alloc.liveAllocs, 0u);

    alloc.failAfter = 1000u;
    alloc.totalAllocs = 0u;
    pool->init(alloc.ops(), /*capBlocks=*/2u);
    amdgpu::env_reset(256ull << 20, 256ull << 20);
    amdgpu::Session sCap {};
    amdgpu::PtMem pmCap { &sCap };
    for (uint32_t i = 0u; i < 16u; ++i) {
        expect(pmCap.alloc_page() != 0ull, "PT page alloc succeeds past shadow cap");
    }
    expect_u("shadow activeBlocks capped strictly at maxBlocks=2", pool->activeBlocks, 2u);
    expect_u("shadow peakBlocks never exceeded maxBlocks=2", pool->peakBlocks, 2u);

    pt_shadow_set_active(nullptr);
    pool->destroy();
    expect_u("capped pool destroy frees all allocs", alloc.liveAllocs, 0u);
    delete pool;
}

void test_s3_restore_and_hash_stress() {
    amdgpu::env_reset(256ull << 20, 256ull << 20);
    CountingAlloc alloc {};
    auto *pool = new PtShadowPool();
    pool->init(alloc.ops(), kPtShadowDefaultCapBlocks);
    pt_shadow_set_active(pool);

    amdgpu::Session s {};
    amdgpu::PtMem pm { &s };
    s.rootPa = pm.alloc_page();
    const uint64_t lf = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE, false, false, true);
    expect_u("S3 pre-suspend huge map", pt_map_tx(s.rootPa, 0x40000000ull, (4ull << 20) / kPage, 0x500000000ull, lf, pm, true), kOk);
    expect_u("S3 pre-suspend 4K map",   pt_map_tx(s.rootPa, 0x10000000ull, 8ull, 0x600000000ull, lf, pm, false), kOk);

    // 1. Evict all gPt blocks to Host-RAM buffers (simulating n1c_s3_evict_vram).
    struct EvictBuf { uint64_t mc; uint64_t pa; std::array<uint64_t, 2048> data; };
    std::vector<EvictBuf> evicted;
    for (uint32_t i = 0u; i < amdgpu::gPtN; ++i) {
        EvictBuf eb {};
        eb.mc = amdgpu::gPt[i].gpu_va;
        eb.pa = amdgpu::pa_of_mc(eb.mc);
        for (uint32_t e = 0u; e < 2048u; ++e) {
            eb.data[e] = read_vram_direct(eb.pa + static_cast<uint64_t>(e) * 8ull);
        }
        evicted.push_back(eb);
    }

    // 2. Wipe VRAM (power loss during S3) and perturb shadow to verify sync_block_from_host restores it.
    amdgpu::gBarMem.clear();
    for (uint32_t i = 0u; i < amdgpu::gPtN; ++i) {
        if (pool->slots[i].data != nullptr) {
            pool->slots[i].data[0] = 0xDEADBEEF12345678ull;
        }
    }

    // 3. Restore VRAM + sync Host-RAM shadow from Host-RAM evict buffers (0 BAR0 reads).
    amdgpu::gBarReads = 0ull;
    for (const auto &eb : evicted) {
        const uint64_t vramOff = eb.mc - amdgpu::gCtx->gmc.vram_start;
        for (uint32_t e = 0u; e < 2048u; ++e) {
            amdgpu::gBarMem[vramOff + static_cast<uint64_t>(e) * 8ull] = eb.data[e];
        }
        expect(pool->sync_block_from_host(eb.pa, eb.data.data(), kPtShadowBlockBytes),
               "sync_block_from_host succeeds for PT block");
    }
    expect_u("ZERO BAR0 reads during S3 shadow sync", amdgpu::gBarReads, 0ull);
    expect_u("shadow matches VRAM after S3 restore", pool->verify_against_vram(read_vram_direct), 0ull);
    expect_u("post-S3 huge walk intact", pt_walk(s.rootPa, 0x40123000ull, pm, nullptr), 0x500123000ull);
    expect_u("post-S3 4K walk intact",   pt_walk(s.rootPa, 0x10007000ull, pm, nullptr), 0x600007000ull);
    expect_u("ZERO BAR0 reads on post-S3 walks", amdgpu::gBarReads, 0ull);

    // 4. Test resync_from_vram after external VRAM mutation.
    const uint64_t rootOff = s.rootPa - amdgpu::gCtx->gmc.vram_base_offset;
    amdgpu::gBarMem[rootOff + 511ull * 8ull] = 0x1234500000000001ull;
    expect(pool->verify_against_vram(read_vram_direct) == 1ull, "verify detects external VRAM mutation");
    expect_u("resync_from_vram updates active blocks", pool->resync_from_vram(read_vram_direct), pool->activeBlocks);
    expect_u("shadow matches VRAM after resync_from_vram", pool->verify_against_vram(read_vram_direct), 0ull);

    // 5. Hash table backward-shift deletion stress (insert 256, remove evens, verify odds).
    pool->destroy();
    pool->init(alloc.ops(), 512u);
    for (uint16_t i = 0u; i < 256u; ++i) {
        const uint64_t basePa = 0x300000000ull + static_cast<uint64_t>(i) * kPtShadowBlockBytes;
        expect(pool->ensure_slot(i, basePa), "hash stress insert");
        pool->slots[i].data[0] = 0xABCD0000ull + i;
    }
    for (uint16_t i = 0u; i < 256u; i += 2u) {
        pool->release_slot(i);
    }
    bool hashOk = true;
    for (uint16_t i = 0u; i < 256u; ++i) {
        const uint64_t pagePa = 0x300000000ull + static_cast<uint64_t>(i) * kPtShadowBlockBytes + 0x2000ull;
        uint64_t outBase = 0ull;
        uint64_t *blk = pool->find_block(pagePa, &outBase);
        if ((i & 1u) == 0u) {
            if (blk != nullptr) hashOk = false;
        } else {
            if (blk == nullptr || blk[0] != 0xABCD0000ull + i) hashOk = false;
        }
    }
    expect(hashOk, "backward-shift hash deletion preserves every remaining block lookup");

    pt_shadow_set_active(nullptr);
    pool->destroy();
    expect_u("hash stress frees every shadow allocation", alloc.liveAllocs, 0u);
    delete pool;
}

// A slot that was mapped with 4 KiB pages must get a huge page again once it is empty.
void test_empty_table_makes_room_for_huge_page() {
    amdgpu::env_reset(256ull << 20, 256ull << 20);
    CountingAlloc alloc;
    auto *pool = new PtShadowPool;
    pool->init(alloc.ops(), 512u);
    pt_shadow_set_active(pool);

    amdgpu::Session s;
    amdgpu::PtMem setup{ &s };
    s.rootPa = setup.alloc_page();
    const uint64_t va = 0xFFFF800040000000ull;
    const uint64_t pa = 0x140000000ull;
    const uint64_t rw = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE, false, false, false);
    const uint64_t pages = 4ull * kHuge2mPages;
    uint64_t leaf = 0ull;
    auto isHuge = [&](uint64_t at) {
        amdgpu::PtMem m{ &s };
        return pt_walk(s.rootPa, at, m, &leaf) != 0ull && entry_is_huge2m(leaf);
    };
    auto map = [&](uint64_t at, uint64_t n, bool huge, bool retire) {
        amdgpu::PtMem m{ &s };
        m.mayRetire = retire;
        return pt_map_tx(s.rootPa, at, n, pa, rw, m, huge);
    };
    auto unmap = [&](uint64_t at, uint64_t n) {
        amdgpu::PtMem m{ &s };
        return pt_unmap_tx(s.rootPa, at, n, m);
    };

    expect_u("4 KiB map", map(va, pages, false, true), kOk);
    expect_u("4 KiB unmap", unmap(va, pages), kOk);
    expect_u("huge map over empty tables", map(va, pages, true, true), kOk);
    expect(isHuge(va) && isHuge(va + 3ull * kHuge2mBytes), "reused address gets huge pages");
    expect_u("four tables wait for the flush", s.nPtRetired, 4u);
    expect_u("none can be reused before the flush", s.nPtSpare, 0u);

    const uint64_t vaB = va + (64ull << 20);
    const uint32_t before = s.ptPages;
    expect_u("map before the flush", map(vaB, 1ull, false, false), kOk);
    expect_u("it takes a new table", s.ptPages, before + 1u);

    amdgpu::PtMem::settle_retired(&s, true);
    expect(s.nPtSpare == 4u && s.nPtRetired == 0u, "tables can be reused after the flush");
    const uint32_t counted = s.ptPages;
    expect_u("map after the flush", map(vaB + kHuge2mBytes, 1ull, false, false), kOk);
    expect(s.ptPages == counted && s.nPtSpare == 3u, "it reuses a spare table");
    expect(!isHuge(vaB + kHuge2mBytes), "4 KiB leaf in the reused table");

    // One page is still mapped in the slot: its table must stay.
    expect_u("huge map next to a live page is refused", map(vaB, kHuge2mPages, true, true) == kOk && isHuge(vaB) ? 1u : 0u, 0u);

    // A failed flush drops the tables.
    expect_u("unmap huge", unmap(va, pages), kOk);
    expect_u("4 KiB again", map(va, pages, false, true), kOk);
    expect_u("unmap 4 KiB", unmap(va, pages), kOk);
    const uint32_t spares = s.nPtSpare;
    expect_u("huge again", map(va, pages, true, true), kOk);
    amdgpu::PtMem::settle_retired(&s, false);
    expect(s.nPtSpare == spares && s.nPtRetired == 0u, "nothing is reused after a failed flush");

    // No growth over many rounds.
    amdgpu::PtMem::settle_retired(&s, true);
    uint32_t steady = 0u;
    for (uint32_t i = 0u; i < 300u; ++i) {
        expect(unmap(va, pages) == kOk && map(va, pages, false, true) == kOk && unmap(va, pages) == kOk &&
               map(va, pages, true, true) == kOk && isHuge(va), "round");
        amdgpu::PtMem::settle_retired(&s, true);
        if (i == 0u) steady = s.ptPages;
    }
    expect_u("page tables do not grow", s.ptPages, steady);

    // Out of memory in the middle: the spare tables come back empty.
    expect(s.nPtSpare == 4u, "four spare tables before the failure");
    amdgpu::gCtx->gmc.vram_alloc.freeBytes = 0ull;
    const uint32_t tail = 4u - s.pagesInBlk;
    const uint64_t vaC = va + (128ull << 20);
    amdgpu::PtMem oom{ &s };
    expect_u("map without room for its tables", pt_map_tx(s.rootPa, vaC, (4ull + tail + 1ull) * kHuge2mPages, pa, rw, oom, false), kNoMemory);
    oom.hold_rollback();
    oom.finish_rollback(true);
    expect_u("spare tables are back", s.nPtSpare, 4u);
    bool empty = true;
    for (uint32_t i = 0u; i < s.nPtSpare; ++i) {
        for (uint32_t e = 0u; e < 512u; ++e) empty = empty && oom.rd(s.ptSpare[i], e) == 0ull;
    }
    expect(empty, "spare tables are empty");
    expect(isHuge(va), "other mappings are untouched");
    amdgpu::PtMem oom2{ &s };
    expect_u("fails again", pt_map_tx(s.rootPa, vaC, (4ull + tail + 1ull) * kHuge2mPages, pa, rw, oom2, false), kNoMemory);
    oom2.hold_rollback();
    oom2.finish_rollback(false);
    expect_u("a failed flush also drops reused spares", s.nPtSpare, 0u);
    expect_u("shadow matches VRAM", pool->verify_against_vram(read_vram_direct), 0ull);

    pt_shadow_set_active(nullptr);
    pool->destroy();
    delete pool;
}

} // namespace

int main() {
    test_boot_policy();
    test_differential_zero_bar0_reads();
    test_rollback_and_quarantine_with_shadow();
    test_oom_fallback_and_cap_enforcement();
    test_s3_restore_and_hash_stress();
    test_empty_table_makes_room_for_huge_page();
    std::printf("gpuvm_shadow_test: %d checks, %d failed\n", gRun, gFail);
    return gFail ? 1 : 0;
}
