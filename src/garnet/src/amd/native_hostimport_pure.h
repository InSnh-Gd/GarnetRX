// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// native_hostimport_pure.h: Pure host-memory import validation, scattered
// physical-page collection, PCI BAR / DRAM-top exclusion guard, scattered
// 4-level GFX12 page-table mappers, and release lifecycle rules.

#pragma once

#include <stdint.h>

#include "garnet_submit_pure.h"

namespace rdna4native { namespace s1c {

constexpr uint64_t kImportMaxBo    = 4096ull << 20;
constexpr uint64_t kImportCap      = 4096ull << 20;
constexpr uint32_t kImportMaxPages = (uint32_t)(kImportMaxBo / kPage);
constexpr uint64_t kImportUserMax  = 0x0000800000000000ull; // x86-64 user half ceiling

enum HostRelMode : uint32_t {
    kHostRelNormal  = 0u,
    kHostRelClosing = 1u,
    kHostRelLeak    = 2u,
};

enum PageVerdict : uint32_t {
    kPageOk        = 0u,
    kPageNoBars    = 1u,
    kPageInBar     = 2u,
    kPageAboveDram = 3u,
    kPageBadAddr   = 4u,
};

struct PciBar {
    uint64_t base;
    uint64_t size;
};

constexpr uint32_t kMaxPciBars = 128u;

struct ImportChk {
    uint32_t rc;
    uint64_t pages;
    uint64_t gpuStripped;
};

constexpr ImportChk import_args_check(uint64_t hostVa, uint64_t size,
                                      uint64_t flags, uint64_t gpuVa) {
    ImportChk r { kBadArg, 0ull, 0ull };
    if (hostVa == 0ull || size == 0ull || size > kImportMaxBo) return r;
    if (((hostVa | size) & (kPage - 1ull)) != 0ull) return r;
    if (hostVa >= kImportUserMax || size > kImportUserMax - hostVa) return r;
    if ((flags >> 32) != 0ull) return r;
    const uint32_t fl32 = static_cast<uint32_t>(flags);
    if (gpuVa == 0ull) {
        if (fl32 != 0u) return r;
        r.rc    = kOk;
        r.pages = size >> kPageShift;
        return r;
    }
    if ((fl32 & RDNA4N_VM_PAGE_PRT) != 0u || !vm_flags_ok(fl32)) return r;
    if ((fl32 & (RDNA4N_VM_PAGE_READABLE | RDNA4N_VM_PAGE_WRITEABLE)) == 0u) return r;
    if ((gpuVa & (kPage - 1ull)) != 0ull) return r;
    if (pt_va_precheck(gpuVa, size >> kPageShift) != kOk) return r;
    r.rc          = kOk;
    r.pages       = size >> kPageShift;
    r.gpuStripped = va_strip(gpuVa);
    return r;
}

constexpr ImportChk import_check(uint64_t hostVa, uint64_t size,
                                 uint64_t flags, uint64_t gpuVa,
                                 uint64_t heldBytes) {
    ImportChk r = import_args_check(hostVa, size, flags, gpuVa);
    if (r.rc != kOk) return r;
    if (would_exceed(heldBytes, size, kImportCap)) {
        r.rc = kNoMemory;
        return r;
    }
    return r;
}

constexpr ImportChk import_check_sys(uint64_t hostVa, uint64_t size,
                                     uint64_t flags, uint64_t gpuVa,
                                     uint64_t heldPlusPending, uint64_t sysCap) {
    ImportChk r = import_args_check(hostVa, size, flags, gpuVa);
    if (r.rc != kOk) return r;
    if (would_exceed(heldPlusPending, size, sysCap)) {
        r.rc = kNoMemory;
        return r;
    }
    return r;
}

constexpr uint64_t import_after_free(uint64_t held, uint64_t size) {
    return held >= size ? (held - size) : 0ull;
}

constexpr bool host_may_release(uint32_t mode) {
    return mode == kHostRelNormal || mode == kHostRelClosing;
}

constexpr uint32_t host_vm_flags(uint32_t vmFlags, bool hostReadOnly) {
    return hostReadOnly ? (vmFlags & ~RDNA4N_VM_PAGE_WRITEABLE) : vmFlags;
}

constexpr bool memory_may_free_after_flush(uint32_t flushRc) {
    return flushRc == kOk;
}

constexpr bool session_unchanged(uint32_t seqAtEntry, uint32_t seqNow) {
    return seqAtEntry != 0u && seqAtEntry == seqNow;
}

constexpr uint32_t import_page_verdict(uint64_t pa, const PciBar *bars,
                                       uint32_t nBars, uint64_t dramTop) {
    if (bars == nullptr || nBars == 0u) return kPageNoBars;
    if (pa == 0ull || (pa & (kPage - 1ull)) != 0ull || pa > ~0ull - kPage) return kPageBadAddr;
    const uint64_t pageEnd = pa + kPage;
    for (uint32_t i = 0u; i < nBars; ++i) {
        if (bars[i].size == 0ull) continue;
        const uint64_t bStart = bars[i].base;
        const uint64_t bEnd   = (bStart <= ~0ull - bars[i].size) ? (bStart + bars[i].size) : ~0ull;
        if (pa < bEnd && bStart < pageEnd) return kPageInBar;
    }
    if (dramTop != 0ull && (pa >= dramTop || pageEnd > dramTop)) return kPageAboveDram;
    return kPageOk;
}

constexpr bool import_page_allowed(uint64_t pa, const PciBar *bars,
                                   uint32_t nBars, uint64_t dramTop) {
    return import_page_verdict(pa, bars, nBars, dramTop) == kPageOk;
}

inline uint64_t import_first_refused(const uint64_t *pages, uint64_t count,
                                     const PciBar *bars, uint32_t nBars, uint64_t dramTop) {
    if (pages == nullptr || count == 0ull) return 0ull;
    for (uint64_t i = 0ull; i < count; ++i) {
        if (!import_page_allowed(pages[i], bars, nBars, dramTop)) return i;
    }
    return count;
}

template <class Seg>
inline uint32_t collect_pages(Seg &seg, uint64_t size, uint64_t *out, uint32_t cap) {
    if (out == nullptr || size == 0ull || (size & (kPage - 1ull)) != 0ull) return kBadArg;
    const uint64_t totalPages = size >> kPageShift;
    if (totalPages > cap) return kBadArg;
    uint64_t off = 0ull;
    uint64_t idx = 0ull;
    while (off < size) {
        uint64_t runLen = 0ull;
        const uint64_t pa = seg.phys(off, &runLen);
        if (pa == 0ull || (pa & (kPage - 1ull)) != 0ull || runLen < kPage) return kNoMemory;
        const uint64_t remBytes = size - off;
        const uint64_t takeBytes = (runLen < remBytes ? runLen : remBytes) & ~(kPage - 1ull);
        if (takeBytes == 0ull) return kNoMemory;
        const uint64_t takePages = takeBytes >> kPageShift;
        if (!pa_encodable(pa) || pa > ~0ull - (takePages - 1ull) * kPage ||
            !pa_encodable(pa + (takePages - 1ull) * kPage)) {
            return kBadArg;
        }
        for (uint64_t k = 0ull; k < takePages; ++k) {
            out[idx++] = pa + k * kPage;
        }
        off += takeBytes;
    }
    return idx == totalPages ? kOk : kNoMemory;
}

template <class Mem>
inline uint32_t pt_map_pages(uint64_t rootPa, uint64_t va, uint64_t pages,
                             const uint64_t *paList, uint64_t flags, Mem &mem) {
    if (rootPa == 0ull || pages == 0ull || paList == nullptr) return kBadArg;
    for (uint64_t i = 0ull; i < pages; ++i) {
        if (!pa_encodable(paList[i])) return kBadArg;
    }
    // Pass 1: allocate all directories/PTBs before writing any leaf.
    for (uint64_t p = 0ull; p < pages;) {
        const uint64_t v = va + p * kPage;
        const uint64_t rem = pages - p;
        const uint32_t iPtb = idx_ptb(v);
        const uint64_t run = (512ull - iPtb) < rem ? (512ull - iPtb) : rem;
        const uint64_t pdb1 = pt_ensure_child(rootPa, idx_pdb2(v), mem);
        if (pdb1 == 0ull) return kNoMemory;
        const uint64_t pdb0 = pt_ensure_child(pdb1, idx_pdb1(v), mem);
        if (pdb0 == 0ull) return kNoMemory;
        if (pt_ensure_child(pdb0, idx_pdb0(v), mem) == 0ull) return kNoMemory;
        p += run;
    }
    // Pass 2: write scattered leaves.
    for (uint64_t p = 0ull; p < pages;) {
        const uint64_t v = va + p * kPage;
        const uint64_t rem = pages - p;
        const uint32_t iPtb = idx_ptb(v);
        const uint64_t run = (512ull - iPtb) < rem ? (512ull - iPtb) : rem;
        const uint64_t pdb1 = entry_pa(mem.rd(rootPa, idx_pdb2(v)));
        const uint64_t pdb0 = entry_pa(mem.rd(pdb1, idx_pdb1(v)));
        const uint64_t ptb  = entry_pa(mem.rd(pdb0, idx_pdb0(v)));
        for (uint64_t k = 0ull; k < run; ++k) {
            mem.wr(ptb, iPtb + static_cast<uint32_t>(k), pte_encode(paList[p + k], flags));
        }
        p += run;
    }
    return kOk;
}

template <class Mem>
inline uint32_t pt_map_pages_tx(uint64_t rootPa, uint64_t vaCanon, uint64_t pages,
                                const uint64_t *paList, uint64_t flags, Mem &mem) {
    if (rootPa == 0ull || paList == nullptr || pt_va_precheck(vaCanon, pages) != kOk) return kBadArg;
    for (uint64_t i = 0ull; i < pages; ++i) {
        if (!pa_encodable(paList[i])) return kBadArg;
    }
    const auto snap = mem.snapshot();
    const uint32_t rc = pt_map_pages(rootPa, vaCanon, pages, paList, flags, mem);
    if (rc != kOk) {
        pt_unmap(rootPa, vaCanon, pages, mem);
        mem.rollback(snap, rootPa, vaCanon, pages);
    }
    return rc;
}

template <class Mem>
inline uint32_t pt_replace_pages_tx(uint64_t rootPa, uint64_t vaCanon, uint64_t pages,
                                    const uint64_t *paList, uint64_t flags, Mem &mem) {
    if (rootPa == 0ull || paList == nullptr || pt_va_precheck(vaCanon, pages) != kOk) return kBadArg;
    for (uint64_t i = 0ull; i < pages; ++i) {
        if (!pa_encodable(paList[i])) return kBadArg;
    }
    const auto snap = mem.snapshot();
    SplitUndo undo[2] {};
    uint32_t undoN = 0u;
    for (uint64_t p = 0ull; p < pages;) {
        const uint64_t v = vaCanon + p * kPage;
        const uint64_t rem = pages - p;
        const uint32_t iPtb = idx_ptb(v);
        const uint64_t run = (512ull - iPtb) < rem ? (512ull - iPtb) : rem;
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
        const uint64_t v = vaCanon + p * kPage;
        const uint64_t rem = pages - p;
        const uint32_t iPtb = idx_ptb(v);
        const uint64_t run = (512ull - iPtb) < rem ? (512ull - iPtb) : rem;
        const uint64_t pdb1 = entry_pa(mem.rd(rootPa, idx_pdb2(v)));
        const uint64_t pdb0 = entry_pa(mem.rd(pdb1, idx_pdb1(v)));
        const uint64_t ptb  = entry_pa(mem.rd(pdb0, idx_pdb0(v)));
        for (uint64_t k = 0ull; k < run; ++k) {
            mem.wr(ptb, iPtb + static_cast<uint32_t>(k), pte_encode(paList[p + k], flags));
        }
        p += run;
    }
    return kOk;
}

} } // namespace rdna4native::s1c
