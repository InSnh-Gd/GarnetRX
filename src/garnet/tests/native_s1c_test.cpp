// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for Garnet native GPU submission pure logic:
// BO placement, GTT limits, GemVa validation, 4-level GFX12 page tables
// (with 2 MiB huge pages and transactional rollback), sorted VA interval
// indexing, command-submission parsing, PM4 builders, ring math, and hang state.

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "garnet_app_policy_pure.h"
#include "amdgpu_vram.h"
#include "garnet_submit_pure.h"

namespace {

using namespace rdna4native;
using namespace rdna4native::s1c;

struct Suite {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const char *label) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    }
};

struct FakePtMem {
    uint64_t next_pa = 0x100000ull;
    uint32_t alloc_limit = 64u;
    uint32_t alloc_count = 0u;
    std::unordered_map<uint64_t, std::array<uint64_t, 512>> tables;

    struct Snap {
        uint64_t next_pa;
        uint32_t alloc_count;
        std::unordered_map<uint64_t, std::array<uint64_t, 512>> tables;
    };

    uint64_t alloc_page() {
        if (alloc_count >= alloc_limit) return 0ull;
        const uint64_t pa = next_pa;
        next_pa += kPage;
        ++alloc_count;
        tables[pa].fill(0ull);
        return pa;
    }

    uint64_t rd(uint64_t pa, uint32_t idx) const {
        auto it = tables.find(pa);
        return it == tables.end() ? 0ull : it->second[idx];
    }

    void wr(uint64_t pa, uint32_t idx, uint64_t val) {
        tables[pa][idx] = val;
    }

    Snap snapshot() const { return Snap{next_pa, alloc_count, tables}; }

    void rollback(const Snap &s, uint64_t, uint64_t, uint64_t) {
        next_pa = s.next_pa;
        alloc_count = s.alloc_count;
        tables = s.tables;
    }
};

void test_placement_gtt_and_seq_tags(Suite &s) {
    // Boot-arg defaults & async compute activation
    s.check(dcc_boot_enabled(false, 0u) && !dcc_boot_enabled(true, 0u) && dcc_boot_enabled(true, 1u),
            "dcc boot-arg defaults ON");
    s.check(hugepage_boot_enabled(false, 0u) && !hugepage_boot_enabled(true, 0u), "hugepage boot-arg defaults ON");
    s.check(async_compute_active(true, true, true) && !async_compute_active(true, false, true),
            "async compute requires mapped + tested + enabled");

    // BO zeroing & 2 MiB alignment promotion
    s.check(bo_zero_kind(true, false) == kBoZeroBar0, "visible non-DCC zeros via BAR0");
    s.check(bo_zero_kind(false, false) == kBoZeroSdma, "invisible non-DCC zeros via SDMA");
    s.check(bo_zero_kind(true, true) == kBoZeroGfxPt, "DCC BO zeros via GFX PT");
    s.check(bo_needs_free_gl2_inv(true, true) && !bo_needs_free_gl2_inv(false, true),
            "visible DCC needs GL2 invalidate on free");
    s.check(bo_alloc_align(4ull << 20, kPage, true) == kHuge2mBytes, "2 MiB-multiple BO promoted to 2 MiB align");
    s.check(bo_alloc_align(4ull << 20, kPage, false) == kPage, "hugepage off preserves 4 KiB align");
    {
        const uint64_t pool = 1ull << 30, odd = (65ull << 20) + 0x10000ull;
        s.check(bo_place_align(odd, 0x10000ull, pool, pool, true) == kHuge2mBytes, "odd-sized BO prefers 2 MiB placement");
        s.check(bo_place_align(odd, 0x10000ull, pool / 5ull - 1ull, pool, true) == 0x10000ull,
                "odd-sized BO keeps its alignment in a nearly full pool");
        s.check(bo_place_align(4ull << 20, kPage, 0ull, pool, true) == kHuge2mBytes,
                "2 MiB-multiple BO prefers 2 MiB placement at any occupancy");
        s.check(bo_place_align(odd, 0x10000ull, pool, pool, false) == 0x10000ull, "garnet-align2m=0 keeps the alignment");
        s.check(bo_place_align(1ull << 20, kPage, pool, pool, true) == kPage, "sub-2 MiB BO is unaffected");

        amdgpu::VRAMBumpAllocator pa;
        pa.init(0x800000000ull, 16ull << 20);
        amdgpu::VRAMAllocation x {}, y {}, z {};
        s.check(pa.alloc(0x10000ull, 0x10000ull, &x) &&
                    pa.alloc_preferring((5ull << 20) + 0x10000ull, 0x10000ull, kHuge2mBytes, &y) &&
                    (y.gpu_va & (kHuge2mBytes - 1ull)) == 0ull && y.size == (5ull << 20) + 0x10000ull,
                "preferred placement aligns the start without growing the size");
        s.check(pa.alloc_preferring((8ull << 20) + 0x90000ull, 0x10000ull, kHuge2mBytes, &z) &&
                    (z.gpu_va & (kHuge2mBytes - 1ull)) != 0ull,
                "a span too small for the placement still serves the request");
        pa.free(x); pa.free(y); pa.free(z);
        s.check(pa.bytes_used() == 0ull && pa.largest_free_span() == (16ull << 20), "preferred placements free cleanly");
    }

    // Seqno ring tagging (GFX / Compute / VCN)
    const uint64_t cseq = seq_with_ring(42u, true);
    const uint64_t vseq = seq_with_vcn(99u);
    s.check(seq_is_compute(cseq) && seq_ring_index(cseq) == 1u && seq_raw(cseq) == 42u, "compute seq tag");
    s.check(seq_is_vcn(vseq) && seq_ring_index(vseq) == 2u && seq_raw(vseq) == 99u, "vcn seq tag");
    s.check(seq_ring_index(7u) == 0u && seq_tags_valid(RDNA4N_SEQ_LAST), "gfx seq & SEQ_LAST valid");
    s.check(!seq_tags_valid(RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN | 1u), "dual ring bits rejected");

    // GTT limits scaling: max(512 MiB, round_up_1GiB(physMem / 3)), clamped to min(physMem / 2, 64 GiB)
    const GttLimits zero_lim = gtt_limits(0ull, true);
    s.check(zero_lim.cap == kGttCapLegacy && zero_lim.maxBo == kGttMaxBoLegacy, "unknown physmem falls back to legacy GTT cap");
    const GttLimits ram1_lim = gtt_limits(1ull << 30, false);
    s.check(ram1_lim.cap == kGttCapLegacy && ram1_lim.maxBo == (256ull << 20), "1 GiB host clamps GTT cap to 512 MiB (physMem / 2)");
    const GttLimits ram8_lim = gtt_limits(8ull << 30, false);
    s.check(ram8_lim.cap == (3ull << 30) && ram8_lim.maxBo == kGttMaxBoMax, "8 GiB host scales GTT cap to 3 GiB / 1 GiB BO");
    const GttLimits ram16_lim = gtt_limits(16ull << 30, false);
    s.check(ram16_lim.cap == (6ull << 30) && ram16_lim.maxBo == kGttMaxBoMax, "16 GiB host scales GTT cap to 6 GiB / 1 GiB BO");
    const GttLimits app_lim = gtt_limits(32ull << 30, false);
    const GttLimits ws_lim  = gtt_limits(32ull << 30, true);
    s.check(app_lim.cap == (11ull << 30) && app_lim.maxBo == kGttMaxBoMax, "32 GiB host scales GTT cap to 11 GiB / 1 GiB BO");
    s.check(ws_lim.cap == app_lim.cap && ws_lim.maxBo == app_lim.maxBo, "WindowServer scales with host RAM and matches app GTT cap");
    const GttLimits ram64_lim = gtt_limits(64ull << 30, false);
    s.check(ram64_lim.cap == (22ull << 30) && ram64_lim.maxBo == kGttMaxBoMax, "64 GiB host scales GTT cap to 22 GiB / 1 GiB BO");
    const GttLimits ram128_lim = gtt_limits(128ull << 30, false);
    s.check(ram128_lim.cap == (43ull << 30) && ram128_lim.maxBo == kGttMaxBoMax, "128 GiB host scales GTT cap to 43 GiB / 1 GiB BO");
    const GttLimits ram256_lim = gtt_limits(256ull << 30, false);
    s.check(ram256_lim.cap == kGttCapMax && ram256_lim.maxBo == kGttMaxBoMax, "256 GiB host clamps GTT cap to 64 GiB architectural safety ceiling");
    const GttLimits ramMax_lim = gtt_limits(~0ull, false);
    s.check(ramMax_lim.cap == kGttCapMax && ramMax_lim.maxBo == kGttMaxBoMax, "UINT64_MAX physmem does not overflow and clamps to 64 GiB");
    s.check(gtt_bo_global_cap(app_lim.cap) == app_lim.cap - kGttHostImportReserve &&
            gtt_bo_global_cap(ram128_lim.cap) == ram128_lim.cap - kGttHostImportReserve,
            "bulk GTT BOs reserve 256 MiB global headroom for n1c_bo_import_host");
    s.check(gtt_bo_global_cap(kGttCapLegacy) == kGttCapLegacy,
            "sub-1 GiB legacy GTT cap does not subtract host-import reserve");

    // Placement validation
    s.check(place_decide(0u, 0u, RDNA4N_GEM_DOMAIN_VRAM, 0u).rc == kBadArg, "zero-size BO rejected");
    s.check(place_decide(kPage, 6000u, RDNA4N_GEM_DOMAIN_VRAM, 0u).rc == kBadArg, "non-pow2 align rejected");
    s.check(place_decide(kPage, 0u, 0x80u, 0u).rc == kUnsupported, "unknown domain rejected");
    s.check(place_decide(kPage, 0u, RDNA4N_GEM_DOMAIN_VRAM, 1ull << 50).rc == kUnsupported, "unknown flag rejected");

    const Place p_dcc = place_decide(100u, 0u, RDNA4N_GEM_DOMAIN_VRAM,
                                     RDNA4N_GEM_NO_CPU_ACCESS | RDNA4N_GEM_GFX12_DCC);
    s.check(p_dcc.rc == kOk && p_dcc.size == kPage && p_dcc.hiOk && p_dcc.dcc, "invisible DCC VRAM placement");
    const Place p_gtt = place_decide(kPage * 3u, kPage, RDNA4N_GEM_DOMAIN_GTT, RDNA4N_GEM_UNCACHED);
    s.check(p_gtt.rc == kOk && p_gtt.kind == kPlaceGtt && p_gtt.uc && !p_gtt.dcc, "uncached GTT placement");

    // 32 GiB R9700 BO cap & dynamic MemoryCaps derivation across 8G/12G/16G/32G/Small-BAR
    s.check(kMaxBoBytes == (32ull << 30), "kMaxBoBytes supports 32 GiB R9700");
    s.check(place_decide(24ull << 30, 0u, RDNA4N_GEM_DOMAIN_VRAM, RDNA4N_GEM_NO_CPU_ACCESS).rc == kOk,
            "24 GiB VRAM BO accepted under 32 GiB cap");
    s.check(place_decide((32ull << 30) + kPage, 0u, RDNA4N_GEM_DOMAIN_VRAM, RDNA4N_GEM_NO_CPU_ACCESS).rc == kBadArg,
            ">32 GiB VRAM BO rejected with kBadArg");

    const struct { uint64_t phys; uint64_t visPool; uint64_t hiPool; uint64_t visVram; uint64_t appCap; } kSkuCases[] = {
        { 8ull  << 30, (8ull  << 30) - (64ull << 20), 0ull,                          8ull  << 30, 6ull  << 30 },
        { 12ull << 30, (12ull << 30) - (64ull << 20), 0ull,                          12ull << 30, 9ull  << 30 },
        { 16ull << 30, (16ull << 30) - (64ull << 20), 0ull,                          16ull << 30, 12ull << 30 },
        { 32ull << 30, (32ull << 30) - (64ull << 20), 0ull,                          32ull << 30, 24ull << 30 },
        { 16ull << 30, 192ull << 20,                  (16ull << 30) - (256ull << 20), 256ull << 20, 12ull << 30 },
    };
    for (const auto &c : kSkuCases) {
        const MemoryCapsSnap mc = derive_memory_caps(c.phys, c.visPool, c.hiPool, c.visVram, c.appCap);
        s.check(mc.valid &&
                mc.version == kMemoryCapsVersion &&
                mc.physical == c.phys &&
                mc.pool > 0ull && mc.pool <= mc.physical &&
                mc.visible > 0ull && mc.visible <= mc.pool &&
                mc.applicationBudget > 0ull && mc.applicationBudget <= mc.pool &&
                mc.maxBuffer > 0ull && mc.maxBuffer <= mc.pool &&
                mc.compositeMaxBuffer >= mc.maxBuffer && mc.compositeMaxBuffer <= mc.pool,
                "derive_memory_caps satisfies Garnet,MemoryCaps invariants across all SKUs");
    }
    const MemoryCapsSnap mc32 = derive_memory_caps(32ull << 30, (32ull << 30) - (64ull << 20),
                                                   0ull, 32ull << 30, 24ull << 30);
    s.check(mc32.valid && mc32.maxBuffer == (4ull << 30) && mc32.compositeMaxBuffer == (24ull << 30),
            "32 GiB R9700 exposes 4 GiB maxBuffer and 24 GiB compositeMaxBuffer");
    const MemoryCapsSnap mc8 = derive_memory_caps(8ull << 30, (8ull << 30) - (64ull << 20),
                                                  0ull, 8ull << 30, 6ull << 30);
    s.check(mc8.valid && mc8.maxBuffer == (4ull << 30) && mc8.compositeMaxBuffer == (6ull << 30),
            "8 GiB RX 9060 XT exposes 4 GiB maxBuffer and 6 GiB compositeMaxBuffer");
    const MemoryCapsSnap mcZero = derive_memory_caps(0ull, 0ull, 0ull, 0ull, 0ull);
    s.check(!mcZero.valid, "zero physical VRAM fails closed with valid=false");

    // Cold Garnet,MemoryCaps.application_budget must match warm QueryInfo app_vram_cap across SKUs.
    const struct { uint64_t phys; uint64_t visPool; uint64_t hiPool; uint64_t visVram; uint64_t bootCap; } kColdBudgetCases[] = {
        { 8ull  << 30, 7400ull  << 20, 64ull << 20,                  8ull  << 30, 0ull },
        { 12ull << 30, 11400ull << 20, 64ull << 20,                  12ull << 30, 0ull },
        { 16ull << 30, 15384ull << 20, 64ull << 20,                  16ull << 30, 0ull },
        { 32ull << 30, 31744ull << 20, 64ull << 20,                  32ull << 30, 0ull },
        { 16ull << 30, 192ull   << 20, (16ull << 30) - (256ull << 20), 256ull << 20, g4::kAppVisDefault },
    };
    for (const auto &c : kColdBudgetCases) {
        const uint64_t cap = g4::app_vram_cap(c.visPool, c.hiPool, c.visVram, c.phys, c.bootCap);
        const MemoryCapsSnap mc = derive_memory_caps(c.phys, c.visPool, c.hiPool, c.visVram, cap);
        s.check(mc.valid && mc.applicationBudget == cap &&
                mc.applicationBudget <= g4::app_vis_cap(c.visPool, c.visVram, c.bootCap) + c.hiPool,
                "cold MemoryCaps.application_budget matches warm app_vram_cap across all SKUs");
    }
}

void test_gemva_and_pt_mapper(Suite &s) {
    // GemVa validation & 48-bit canonical seam check
    const uint32_t rw = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE;
    s.check(gemva_check(RDNA4N_VA_OP_MAP, 1u, 0u, rw, 0x100000ull, 0u, kPage, 0u, 0u, 0u, 0u).rc == kOk,
            "nominal VA map accepted");
    s.check(gemva_check(RDNA4N_VA_OP_MAP, 0u, 0u, rw, 0x100000ull, 0u, kPage, 0u, 0u, 0u, 0u).rc == kBadArg,
            "non-PRT map requires handle");
    s.check(gemva_check(RDNA4N_VA_OP_MAP, 0u, 0u, RDNA4N_VM_PAGE_PRT, 0x100000ull, 0u, kPage, 0u, 0u, 0u, 0u).rc == kOk,
            "PRT map allows handle=0");
    s.check(gemva_check(RDNA4N_VA_OP_MAP, 1u, 0u, rw, 0x00007FFFFFFF0000ull, 0u, 0x20000ull, 0u, 0u, 0u, 0u).rc == kBadArg,
            "48-bit sign-seam crossing rejected");
    s.check(range_in_bo(kPage, kPage, 2u * kPage) && !range_in_bo(kPage, 2u * kPage, 2u * kPage),
            "range_in_bo bounds check");

    // 4-level GFX12 PT map, 2 MiB huge page split on partial unmap, and OOM rollback
    FakePtMem mem;
    const uint64_t root = mem.alloc_page();
    const uint64_t va = 0x200000ull;  // 2 MiB aligned
    const uint64_t pa = 0x400000ull;  // 2 MiB aligned
    const uint64_t fl = leaf_flags(rw | RDNA4N_VM_PAGE_EXECUTABLE, false, false, true);
    s.check((fl & kPteDcc) != 0ull && (fl & kPteValid) != 0ull, "VRAM DCC leaf flags set");

    s.check(pt_map_tx(root, va, kHuge2mPages, pa, fl, mem) == kOk, "2 MiB huge-page map succeeds");
    uint64_t leaf = 0ull;
    s.check(pt_walk(root, va + 5u * kPage, mem, &leaf) == pa + 5u * kPage, "pt_walk resolves inside 2 MiB huge page");

    // Partial unmap of 1 page inside 2 MiB huge page must split and leave neighbors intact
    s.check(pt_unmap_tx(root, va + 5u * kPage, 1u, mem) == kOk, "partial unmap splits 2 MiB huge page");
    s.check(pt_walk(root, va + 5u * kPage, mem, &leaf) == 0ull, "unmapped page returns 0");
    s.check(pt_walk(root, va + 4u * kPage, mem, &leaf) == pa + 4u * kPage, "left neighbor survives split");
    s.check(pt_walk(root, va + 6u * kPage, mem, &leaf) == pa + 6u * kPage, "right neighbor survives split");

    // Transactional rollback on allocator exhaustion
    mem.alloc_limit = mem.alloc_count;  // force OOM on next directory allocation
    const uint32_t oom_rc = pt_map_tx(root, 0x400000000ull, 4u, 0x800000ull, fl, mem);
    s.check(oom_rc == kNoMemory && pt_walk(root, 0x400000000ull, mem, &leaf) == 0ull,
            "pt_map_tx rolls back cleanly on OOM");
}

void test_va_index_cs_pm4_and_hang(Suite &s) {
    // Sorted VA interval index + carving + exec coverage
    std::array<VaEnt, 16> maps{};
    std::array<uint16_t, 16> order{};
    uint32_t count = 0u;
    uint32_t hint = 0u;
    uint32_t high_water = 0u;
    const uint32_t slot = va_idx_alloc_slot(maps.data(), 16u, hint);
    const VaEnt ent{0x100000ull, 0x10000ull, 0u, 7u, kIbNeedFlags};
    va_idx_insert_at(maps.data(), order.data(), count, high_water, slot, ent);
    s.check(count == 1u && va_idx_exec_covered_hint(maps.data(), 16u, order.data(), count, 0x101000ull, 256u, nullptr),
            "exec range covered in sorted VA index");

    // Carve middle 4 KiB out of 64 KiB mapping -> splits into 2 entries
    s.check(va_idx_carve(maps.data(), 16u, order.data(), count, hint, high_water, 0x104000ull, kPage, [](uint32_t, int) {}),
            "va_idx_carve splits middle hole");
    s.check(count == 2u && !va_idx_exec_covered_hint(maps.data(), 16u, order.data(), count, 0x104000ull, 64u, nullptr),
            "carved hole is no longer covered");
    s.check(va_idx_remove_handle(maps.data(), order.data(), count, hint, 7u) == 2u && count == 0u,
            "remove_handle cleans all split segments");

    // CS parsing + KGQ & KCQ PM4 submission builders
    struct TestCs {
        rdna4n_cs_in hdr;
        rdna4n_cs_ib ibs[2];
    } cs{};
    cs.hdr.abi = RDNA4N_ABI_VERSION;
    cs.hdr.ctx_id = 1u;
    cs.hdr.num_ibs = 2u;
    cs.hdr.flags = RDNA4N_CS_HAS_FENCE;
    cs.hdr.fence_handle = 2u;
    cs.hdr.fence_offset = 16u;
    cs.ibs[0] = rdna4n_cs_ib{0u, 0u, 0x100000ull, 64u, RDNA4N_HW_IP_GFX, 0u, 0u};
    cs.ibs[1] = rdna4n_cs_ib{0u, 0u, 0x101000ull, 128u, RDNA4N_HW_IP_GFX, 0u, 0u};

    CsView view{};
    s.check(cs_parse(&cs, sizeof(cs), &view) == kOk && view.nIbs == 2u &&
            (view.flags & RDNA4N_CS_HAS_FENCE) != 0u && view.fenceHandle == 2u,
            "cs_parse accepts 2 IBs + fence");
    s.check(cs_parse(&cs, sizeof(cs) - 4u, &view) == kBadArg, "truncated CS rejected");

    const uint64_t ib_vas[2] = {0x100000ull, 0x101000ull};
    const uint32_t ib_bytes[2] = {64u, 128u};
    std::array<uint32_t, 128> pkt{};
    const uint32_t need_gfx = submit_dwords(2u, true);
    const uint32_t built_gfx = build_submit(pkt.data(), static_cast<uint32_t>(pkt.size()),
                                            ib_vas, ib_bytes, 2u, 8u, true,
                                            0x300000ull, 0x400000ull, 99u);
    s.check(built_gfx == need_gfx && built_gfx > 0u, "build_submit matches submit_dwords");

    const uint32_t need_comp = compute_submit_dwords(2u, true);
    const uint32_t built_comp = build_compute_submit(pkt.data(), static_cast<uint32_t>(pkt.size()),
                                                     ib_vas, ib_bytes, 2u, 8u, true,
                                                     0x300000ull, 1u, 0x400000ull, 99u);
    s.check(built_comp == need_comp && built_comp > 0u, "build_compute_submit matches compute_submit_dwords");

    // Ring space, hang detection, and wait resolution
    const uint32_t mask = 4095u;
    s.check(ring_free(0u, 100u, mask) == 3995u && ring_has_space(3995u, 100u), "ring_free math");
    s.check(ring_advance(4090u, 10u, mask) == 4u, "ring_advance wraps cleanly");

    Hang hang{};
    // Cold-start defense: uninitialized Hang{} (tProgress == 0) must never false-trigger
    // hang_detect/hang_expired on the very first submit when uptime >> kHangNs.
    const uint64_t coldUptimeNs = 60ull * 1000000000ull;
    s.check(!hang_expired(hang, 0u, 1u, coldUptimeNs), "cold-start tProgress==0 not expired");
    s.check(!hang_detect(hang, 0u, 1u, coldUptimeNs) && !hang.hung && hang.tProgress == coldUptimeNs,
            "cold-start hang_detect seeds tProgress instead of false-positive hang");
    s.check(!hang_detect(hang, 0u, 1u, coldUptimeNs + kHangNs - 1ull), "before seeded hang threshold not hung");
    s.check(hang_detect(hang, 0u, 1u, coldUptimeNs + kHangNs) && hang.hung, "at seeded hang threshold latches hung");

    hang = Hang{};
    hang_kick(hang, 0u, 0u, 1000ull);
    s.check(!hang_detect(hang, 0u, 1u, 1000ull + kHangNs - 1ull), "before hang threshold not hung");
    s.check(hang_detect(hang, 0u, 1u, 1000ull + kHangNs) && hang.hung, "at hang threshold latches hung");
    s.check(hang_rc(false, true) == kTimeout && hang_rc(true, false) == kAborted, "hang return codes");

    // A ring that completes one job every 100 ms is busy for longer than the cap, not hung.
    hang = Hang{};
    hang_kick(hang, 0u, 0u, 1000ull);
    bool everStalled = false;
    for (uint64_t job = 1u; job <= 40u; ++job) {
        everStalled |= wait_cap_stalled(hang, job, 41u, 1000ull + job * 100000000ull);
    }
    s.check(!everStalled, "40 jobs at 100 ms each are not a hang");
    const uint64_t lastNs = 1000ull + 40u * 100000000ull;
    s.check(!wait_cap_stalled(hang, 40u, 41u, lastNs + kHangNs - 1ull), "no hang before 2 s without progress");
    s.check(wait_cap_stalled(hang, 40u, 41u, lastNs + kHangNs), "2 s without progress is a hang");
    s.check(!wait_cap_stalled(hang, 41u, 41u, lastNs + kHangNs), "an idle ring is not hung");
    hang = Hang{};
    s.check(!wait_cap_stalled(hang, 0u, 1u, coldUptimeNs) && wait_cap_stalled(hang, 0u, 1u, coldUptimeNs + kHangNs),
            "a wait on an unseeded tracker needs its own 2 s");
    hang.hung = true;
    s.check(wait_cap_stalled(hang, 0u, 1u, coldUptimeNs), "a stall found by the poller counts");

    // GFX zero-progress hang threshold stays 8 s (kGfxHangNs).
    {
        constexpr uint64_t kSec = 1000000000ull;
        s.check(kGfxHangNs == 8ull * kSec, "GFX hang threshold is 8 s");

        Hang gfxH{};
        hang_kick(gfxH, 0u, 0u, 1000ull);
        s.check(!wait_cap_stalled(gfxH, 0u, 1u, 1000ull + 5ull * kSec, kGfxHangNs),
                "5 s GFX stall does not trip reset");
        s.check(!hang_detect(gfxH, 0u, 1u, 1000ull + kGfxHangNs - 1ull, kGfxHangNs) && !gfxH.hung,
                "GFX stall just under 8 s does not latch");
        s.check(wait_cap_stalled(gfxH, 0u, 1u, 1000ull + kGfxHangNs, kGfxHangNs),
                "8 s zero-progress GFX stall trips wait_cap_stalled");
        s.check(hang_detect(gfxH, 0u, 1u, 1000ull + kGfxHangNs, kGfxHangNs) && gfxH.hung,
                "8 s zero-progress GFX stall latches hang_detect");
    }

    // Split hang thresholds: KGQ and WS-pending KCQ stay 2 s; non-WS KCQ defaults to 30 s
    // (tunable via garnet-compute-hang-ms) while preserving 2 s interruptible wait slices.
    s.check(kComputeHangNs == 30000000000ull && kWaitCapNs == kHangNs,
            "default non-WS KCQ hang threshold is 30 s with 2 s wait slice cap");
    s.check(compute_hang_ns(false, 0u) == kComputeHangNs &&
            compute_hang_ns(true, 15000u) == 15000000000ull &&
            compute_hang_ns(true, 0u) == kHangNs &&
            compute_hang_ns(true, 500u) == kHangNs &&
            compute_hang_ns(true, 999999u) == kComputeHangMaxMs * 1000000ull,
            "garnet-compute-hang-ms boot-arg clamps cleanly to [2 s, 300 s]");
    s.check(ring_hang_threshold_ns(false, false, kComputeHangNs) == kHangNs &&
            ring_hang_threshold_ns(false, true, kComputeHangNs) == kHangNs &&
            ring_hang_threshold_ns(true, true, kComputeHangNs) == kHangNs &&
            ring_hang_threshold_ns(true, false, kComputeHangNs) == kComputeHangNs &&
            ring_hang_threshold_ns(true, false, 1000000000ull) == kHangNs,
            "KGQ and WS-pending KCQ stay 2 s while non-WS KCQ uses compute threshold");
    s.check(shared_hang_threshold_ns(kHangNs, false) == kHangNs &&
            shared_hang_threshold_ns(kHangNs, true) == kComputeHangNs &&
            shared_hang_threshold_ns(kComputeHangNs, true, kHangNs) == kComputeHangNs,
            "outstanding compute work only ever lengthens a hang threshold");
    // A 4.3 s dispatch holds the shader slots: graphics completes nothing meanwhile, then goes on.
    Hang gfxShared{};
    hang_kick(gfxShared, 20u, 20u, 5000ull);
    bool gfxFalseHang = false;
    for (uint64_t ms = 100u; ms <= 4300u; ms += 100u) {
        gfxFalseHang |= hang_detect(gfxShared, 20u, 53u, 5000ull + ms * 1000000ull,
                                    shared_hang_threshold_ns(kHangNs, true));
    }
    s.check(!gfxFalseHang && !gfxShared.hung &&
            !hang_detect(gfxShared, 53u, 53u, 5000ull + 4400000000ull, kHangNs),
            "graphics waiting for a long compute dispatch is not hung");
    s.check(!hang_detect(gfxShared, 53u, 54u, 5000ull + 4500000000ull, kHangNs) &&
            hang_detect(gfxShared, 53u, 54u, 5000ull + 6600000000ull, shared_hang_threshold_ns(kHangNs, false)),
            "graphics stalled with no compute outstanding is still hung after 2 s");

    Hang kcqHang{};
    const uint64_t kcqStart = 5000ull;
    hang_kick(kcqHang, 10u, 10u, kcqStart);
    bool kcqStalledEarly = false;
    for (uint64_t slice = 1u; slice <= 14u; ++slice) {
        kcqStalledEarly |= wait_cap_stalled(kcqHang, 10u, 11u, kcqStart + slice * kWaitCapNs,
                                            ring_hang_threshold_ns(true, false, kComputeHangNs));
    }
    s.check(!kcqStalledEarly && !kcqHang.hung,
            "14 consecutive 2 s wait slices (28 s) on non-WS KCQ do not trigger hang");
    s.check(!hang_detect(kcqHang, 10u, 11u, kcqStart + kComputeHangNs - 1ull, kComputeHangNs),
            "non-WS KCQ does not hang 1 ns before 30 s");
    s.check(wait_cap_stalled(kcqHang, 10u, 11u, kcqStart + 15u * kWaitCapNs, kComputeHangNs),
            "15th 2 s wait slice (30 s without progress) flags non-WS KCQ stall");
    s.check(hang_detect(kcqHang, 10u, 11u, kcqStart + kComputeHangNs, kComputeHangNs) && kcqHang.hung,
            "non-WS KCQ hang_detect latches at 30 s");
    // Same KCQ tracker with WS work pending trips at 2 s.
    kcqHang = Hang{};
    hang_kick(kcqHang, 10u, 10u, kcqStart);
    s.check(wait_cap_stalled(kcqHang, 10u, 11u, kcqStart + kWaitCapNs,
                             ring_hang_threshold_ns(true, true, kComputeHangNs)),
            "WS-pending KCQ still trips at 2 s slice cap");

    s.check(busy_drain_deadline(true, 5ull) == 5ull + kBusyDrainCapNs &&
            busy_drain_deadline(false, 5ull) == 0ull, "garnet-busy-drain=0 turns the longer wait off");
    s.check(busy_drain_continues(1u, 2u, true, 5ull, 6ull) && !busy_drain_continues(2u, 2u, true, 5ull, 6ull) &&
            !busy_drain_continues(1u, 2u, false, 5ull, 6ull) && !busy_drain_continues(1u, 2u, true, 6ull, 6ull),
            "a drain ends on completion, on a pending suspend and at its deadline");

    uint64_t target = 0u;
    s.check(wait_resolve(RDNA4N_SEQ_LAST, 55u, &target) == kOk && target == 55u, "SEQ_LAST resolves to emitted");
    s.check(wait_resolve(56u, 55u, &target) == kBadArg, "future target rejected");
    s.check(retired_clamped(99u, 55u) == 55u, "retired sample clamped to emitted");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_placement_gtt_and_seq_tags(s);
    test_gemva_and_pt_mapper(s);
    test_va_index_cs_pm4_and_hang(s);
    std::printf("native_s1c_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
