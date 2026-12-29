// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for Garnet host-memory import: argument and budget
// validation, PCI BAR / DRAM-top physical-page exclusion, scattered page
// collection, and transactional 4-level GFX12 scattered PT mapping.

#include <array>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <vector>

#include "GarnetNativeABI.h"
#include "amd/garnet_dma_mapper_pure.h"
#include "amd/native_hostimport_pure.h"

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
    uint64_t next_pa = 0x200000ull;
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

    void wr(uint64_t pa, uint32_t idx, uint64_t val) { tables[pa][idx] = val; }
    Snap snapshot() const { return Snap{next_pa, alloc_count, tables}; }
    void rollback(const Snap &s, uint64_t, uint64_t, uint64_t) {
        next_pa = s.next_pa;
        alloc_count = s.alloc_count;
        tables = s.tables;
    }
};

void test_args_budget_and_lifecycle(Suite &s) {
    const uint32_t rw = RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE;

    // Basic argument checks
    s.check(import_args_check(0x10000ull, 4u * kPage, 0u, 0u).rc == kOk, "unmapped host import accepted");
    s.check(import_args_check(0x10000ull, 4u * kPage, rw, 0u).rc == kBadArg, "nonzero flags with gpuVa=0 rejected");
    s.check(import_args_check(0u, kPage, 0u, 0u).rc == kBadArg, "null hostVa rejected");
    s.check(import_args_check(0x10004ull, kPage, 0u, 0u).rc == kBadArg, "unaligned hostVa rejected");
    s.check(import_args_check(kImportUserMax, kPage, 0u, 0u).rc == kBadArg, "kernel-half hostVa rejected");
    s.check(import_args_check(0x10000ull, kImportMaxBo + kPage, 0u, 0u).rc == kBadArg, "over-4GiB BO rejected");
    s.check(kImportMaxBo == (4096ull << 20) && kImportMaxPages == 1048576u, "single-BO host import cap is 4 GiB (1M pages)");
    const ImportChk max4g = import_args_check(0x100000000ull, kImportMaxBo, rw, 0x100000000ull);
    s.check(max4g.rc == kOk && max4g.pages == kImportMaxPages && max4g.gpuStripped == 0x100000000ull,
            "exact 4 GiB mapped host import accepted without 32-bit truncation");
    s.check(import_args_check(kImportUserMax - kImportMaxBo, kImportMaxBo, 0u, 0u).rc == kOk,
            "4 GiB ending exactly at x86-64 user-half ceiling accepted");
    s.check(import_args_check(kImportUserMax - kImportMaxBo + kPage, kImportMaxBo, 0u, 0u).rc == kBadArg,
            "4 GiB crossing x86-64 user-half ceiling rejected");
    s.check(import_args_check(0x100000000ull, kImportMaxBo, rw, 0x00007FFF80000000ull).rc == kBadArg,
            "4 GiB GPU VA crossing 48-bit sign seam rejected");
    s.check(import_check_sys(0x100000000ull, kImportMaxBo, rw, 0x100000000ull,
                             ~0ull - kImportMaxBo + kPage, ~0ull).rc == kNoMemory,
            "4 GiB wired budget addition overflow fails closed");

    // 4 GiB page-table sizing and per-client / global PT quotas
    const uint64_t pt4gBytes = pt_bytes_upper(kImportMaxPages);
    s.check(pt_leaf_tables(kImportMaxPages) == 2048ull &&
            pt_client_ok(0ull, pt4gBytes) &&
            pt_client_ok(2ull * pt4gBytes, pt4gBytes) &&
            !pt_client_ok(3ull * pt4gBytes, pt4gBytes),
            "4 GiB scattered import needs 2048 leaf PTBs (~8 MiB); 3x fits kPtCap (32 MiB), 4th exceeds");

    // S3 release lifecycle for 4 GiB host-import mappings & RAM/2 wired budget recovery
    const uint64_t cap32g = sys_wired_cap(32ull << 30);
    s.check(cap32g == (16ull << 30), "32 GiB host unified wired RAM cap is 16 GiB (RAM/2)");
    s.check(import_check_sys(0x100000000ull, kImportMaxBo, rw, 0x100000000ull, 12ull << 30, cap32g).rc == kOk &&
            import_check_sys(0x100000000ull, kImportMaxBo, rw, 0x100000000ull, (12ull << 30) + kPage, cap32g).rc == kNoMemory,
            "4 GiB host import enforces RAM/2 global wired cap");
    uint64_t heldBytes = 4ull << 30;
    garnet_dma::MappingStateTracker s3Map{};
    s.check(s3Map.begin_prepare(kImportMaxBo, /*epoch=*/1u, /*iommu=*/true) && s3Map.is_live_for_epoch(1u),
            "4 GiB host DMA mapping prepared at S3 epoch 1");
    s.check(!s3Map.is_live_for_epoch(2u), "S3 epoch bump invalidates pre-sleep 4 GiB DMA mapping");
    s.check(host_may_release(kHostRelClosing), "S3 poisoned-session closing mode permits unwinding wired pages");
    s.check(s3Map.complete_normal() && s3Map.state == garnet_dma::MappingLifecycle::Completed,
            "S3 teardown completes 4 GiB DMA mapping cleanly");
    heldBytes = import_after_free(heldBytes, kImportMaxBo);
    s.check(heldBytes == 0ull, "S3 teardown returns full 4 GiB back to gSysHeldBytes");
    garnet_dma::MappingStateTracker hungMap{};
    s.check(hungMap.begin_prepare(kImportMaxBo, /*epoch=*/2u, /*iommu=*/true) &&
            !host_may_release(kHostRelLeak) &&
            hungMap.quarantine_on_hang() &&
            hungMap.state == garnet_dma::MappingLifecycle::Quarantined,
            "HUNG leak mode quarantines 4 GiB DMA mapping instead of freeing");
    s.check(import_args_check(0x10000ull, kPage, RDNA4N_VM_PAGE_PRT, 0x200000ull).rc == kBadArg,
            "PRT flag forbidden on host import");
    s.check(import_args_check(0x10000ull, kPage, RDNA4N_VM_PAGE_EXECUTABLE, 0x200000ull).rc == kBadArg,
            "exec-only without R/W rejected");
    const ImportChk mapped = import_args_check(0x10000ull, 2u * kPage, rw, 0x400000ull);
    s.check(mapped.rc == kOk && mapped.pages == 2u && mapped.gpuStripped == 0x400000ull, "mapped host import ok");

    // Caps and overflow
    s.check(import_check(0x10000ull, kPage, 0u, 0u, kImportCap).rc == kNoMemory, "cap exceeded returns kNoMemory");
    s.check(import_check_sys(0x10000ull, 2u * kPage, 0u, 0u, kPage, 2u * kPage).rc == kNoMemory,
            "sysCap exceeded returns kNoMemory");
    s.check(import_after_free(10u * kPage, 4u * kPage) == 6u * kPage && import_after_free(kPage, 2u * kPage) == 0u,
            "import_after_free saturates at zero");

    // Read-only stripping & release guards
    s.check((host_vm_flags(rw, true) & RDNA4N_VM_PAGE_WRITEABLE) == 0u, "host read-only strips writeable bit");
    s.check((host_vm_flags(rw, false) & RDNA4N_VM_PAGE_WRITEABLE) != 0u, "writable host preserves writeable bit");
    s.check(host_may_release(kHostRelNormal) && host_may_release(kHostRelClosing) && !host_may_release(kHostRelLeak),
            "leak mode withholds release");
    s.check(memory_may_free_after_flush(kOk) && !memory_may_free_after_flush(kTimeout),
            "backing memory freed only after TLB flush succeeds");
    s.check(session_unchanged(5u, 5u) && !session_unchanged(0u, 0u) && !session_unchanged(5u, 6u),
            "session generation check");
}

void test_bar_exclusion_and_page_collection(Suite &s) {
    const PciBar bars[2] = {
        {0xF0000000ull, 0x10000000ull},
        {0x400000000ull, 0x200000000ull},
    };
    const uint64_t dram_top = 0x800000000ull;

    s.check(import_page_verdict(0x100000ull, nullptr, 0u, dram_top) == kPageNoBars, "missing BAR table fails closed");
    s.check(import_page_verdict(0ull, bars, 2u, dram_top) == kPageBadAddr, "PA 0 rejected");
    s.check(import_page_verdict(0x100004ull, bars, 2u, dram_top) == kPageBadAddr, "unaligned PA rejected");
    s.check(import_page_verdict(0xF0001000ull, bars, 2u, dram_top) == kPageInBar, "PA inside BAR0 rejected");
    s.check(import_page_verdict(0x500000000ull, bars, 2u, dram_top) == kPageInBar, "PA inside 64-bit BAR rejected");
    s.check(import_page_verdict(dram_top, bars, 2u, dram_top) == kPageAboveDram, "PA at/above DRAM top rejected");
    s.check(import_page_allowed(0x20000000ull, bars, 2u, dram_top), "normal DRAM PA allowed");

    const uint64_t batch[3] = {0x20000000ull, 0xF0002000ull, 0x20004000ull};
    s.check(import_first_refused(batch, 3u, bars, 2u, dram_top) == 1u, "first_refused identifies BAR page at index 1");

    // Scattered segment collection
    struct SegProvider {
        uint64_t phys(uint64_t off, uint64_t *len) const {
            if (off < 2u * kPage) {
                *len = 2u * kPage - off;
                return 0x10000000ull + off;
            }
            *len = 2u * kPage;
            return 0x30000000ull + (off - 2u * kPage);
        }
    } seg;

    uint64_t collected[4]{};
    s.check(collect_pages(seg, 4u * kPage, collected, 4u) == kOk, "collect_pages gathers 2 scattered runs");
    s.check(collected[0] == 0x10000000ull && collected[1] == 0x10001000ull &&
            collected[2] == 0x30000000ull && collected[3] == 0x30001000ull, "collected PAs match segments");
    s.check(collect_pages(seg, 4u * kPage, collected, 2u) == kBadArg, "insufficient output cap rejected");
}

void test_scattered_pt_mapping(Suite &s) {
    FakePtMem mem;
    const uint64_t root = mem.alloc_page();
    const uint64_t sys_flags = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE, false, true, false);
    s.check((sys_flags & kPteSystem) != 0ull && (sys_flags & kPteSnooped) != 0ull, "system PTE sets System+Snooped");

    // Map a 2 MiB huge page first, then replace 4 scattered pages inside it via pt_replace_pages_tx
    const uint64_t base_va = 0x200000ull;
    const uint64_t vram_flags = leaf_flags(RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE, false, false, false);
    s.check(pt_map_tx(root, base_va, kHuge2mPages, 0x400000ull, vram_flags, mem) == kOk, "initial 2 MiB huge map");

    const uint64_t host_pas[4] = {0x11000000ull, 0x22000000ull, 0x33000000ull, 0x44000000ull};
    s.check(pt_replace_pages_tx(root, base_va + 2u * kPage, 4u, host_pas, sys_flags, mem) == kOk,
            "pt_replace_pages_tx splits huge page and installs scattered host pages");

    uint64_t leaf = 0ull;
    s.check(pt_walk(root, base_va + 1u * kPage, mem, &leaf) == 0x401000ull, "untouched neighbor remains VRAM");
    for (uint64_t i = 0u; i < 4u; ++i) {
        s.check(pt_walk(root, base_va + (2u + i) * kPage, mem, &leaf) == host_pas[i] &&
                (leaf & kPteSystem) != 0ull, "replaced page points to scattered host PA");
    }

    // OOM rollback during pt_map_pages_tx leaves no stale entries
    mem.alloc_limit = mem.alloc_count;
    s.check(pt_map_pages_tx(root, 0x800000000ull, 4u, host_pas, sys_flags, mem) == kNoMemory,
            "pt_map_pages_tx fails cleanly on OOM");
    s.check(pt_walk(root, 0x800000000ull, mem, &leaf) == 0ull, "rolled-back range remains unmapped");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_args_budget_and_lifecycle(s);
    test_bar_exclusion_and_page_collection(s);
    test_scattered_pt_mapping(s);
    std::printf("native_hostimport_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
