// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_dma_mapper.cpp: Native AppleVTD (IOMapper) device binding,
// persistent IODMACommand::kMapped lifecycle, hang-quarantine accounting,
// and A/B DMA readback telemetry implementation.

#include "garnet_dma_mapper.h"
#include "amdgpu_log.h"
#include "amdgpu_sysmem.h"
#include "ramtop_pure.h"

#ifdef KERNEL
#include <IOKit/IODMACommand.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMapper.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSMetaClass.h>
#include <pexpert/pexpert.h>
#include <string.h>
#endif

#define DMAMAP_LOG(fmt, ...) AMDGPU_LOG("iommu", fmt, ##__VA_ARGS__)

namespace amdgpu {

namespace {

constexpr uint32_t kSegBatchCap = 16u;

#ifdef KERNEL
IOMapper                 *gActiveMapper     { nullptr };
IOLock                   *gTelemLock        { nullptr };
#endif

garnet_dma::MapperPolicyDecision gPolicy    {};
char                      gMapperName[64]   { "none" };
volatile uint64_t         gS3Epoch          { 1ull };
volatile uint64_t         gActiveMappings   { 0ull };
volatile uint64_t         gActiveBytes      { 0ull };
volatile uint64_t         gQuarMappings     { 0ull };
volatile uint64_t         gQuarBytes        { 0ull };

// A/B DMA telemetry counters (lockless atomics for counts; leaf gTelemLock for latency reservoirs).
volatile uint64_t         gReadbackCount    { 0ull };
volatile uint64_t         gReadbackFail     { 0ull };
volatile uint64_t         gDirectIovaCount  { 0ull };
volatile uint64_t         gBounceFallback   { 0ull };
volatile uint64_t         gTlbFlushCount    { 0ull };
volatile uint64_t         gTlbFlushSkipped  { 0ull };
volatile uint64_t         gVmFaultCount     { 0ull };
volatile uint64_t         gLruHits          { 0ull };
volatile uint64_t         gLruMisses        { 0ull };
volatile uint64_t         gLruEvictions     { 0ull };
volatile uint64_t         gLruCachedBytes   { 0ull };
volatile uint32_t         gLruCachedEntries { 0u };
volatile uint32_t         gGartSlotsTotal   { 0u };
volatile uint32_t         gGartSlotsInUse   { 0u };
volatile uint64_t         gSgRefuseLogCount { 0ull };

#ifdef KERNEL
inline bool should_log_sg_refuse(uint64_t *outSeq) {
    const uint64_t n = __atomic_add_fetch(&gSgRefuseLogCount, 1ull, __ATOMIC_RELAXED);
    if (outSeq) *outSeq = n;
    return (n <= 8ull) || ((n & (n - 1ull)) == 0ull);
}

inline const char *import_verdict_name(uint32_t v) {
    switch (v) {
        case rdna4native::s1c::kPageNoBars:    return "no_pci_bars";
        case rdna4native::s1c::kPageInBar:     return "in_pci_bar";
        case rdna4native::s1c::kPageAboveDram: return "above_dram_top";
        case rdna4native::s1c::kPageBadAddr:   return "bad_page_addr";
        default:                               return "pci_bar_guard";
    }
}
#endif

garnet_dma::LatencyWindow gSdmaLatency {};
garnet_dma::LatencyWindow gCpuLatency  {};

#ifdef KERNEL
void ensure_telem_lock() {
    if (__atomic_load_n(&gTelemLock, __ATOMIC_ACQUIRE) != nullptr) return;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return;
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gTelemLock, &expected, fresh, false,
                                     __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
    }
}

IOMapper *effective_mapper() {
    if (!gPolicy.iommuActive) return nullptr;

    // Use the retained device/system mapper bound in dma_mapper_init() for the
    // full driver lifetime (released only in dma_mapper_teardown()), avoiding
    // repeated copyMapperForDevice() + immediate release() per DMA allocation.
    if (gActiveMapper != nullptr) {
        return gActiveMapper;
    }
    const uintptr_t raw = reinterpret_cast<uintptr_t>(IOMapper::gSystem);
    return garnet_dma::system_mapper_ptr_valid(raw) ? IOMapper::gSystem : nullptr;
}
#endif

} // namespace

kern_return_t dma_mapper_init(IOPCIDevice *pciDev) {
#ifdef KERNEL
    ensure_telem_lock();

    // Release any stale state from a previous partial start attempt.
    dma_mapper_teardown();

    // Step 1: Resolve XNU early-boot IOMapper sentinel BEFORE checking gSystem / device mapper.
    const uintptr_t rawPre = reinterpret_cast<uintptr_t>(IOMapper::gSystem);
    if (garnet_dma::system_mapper_is_pending_sentinel(rawPre)) {
        DMAMAP_LOG("init: waiting for system IOMapper (sentinel=%#lx)",
                   static_cast<unsigned long>(rawPre));
    }
    IOMapper::checkForSystemMapper();
    const uintptr_t rawPost = reinterpret_cast<uintptr_t>(IOMapper::gSystem);

    uint32_t iommuArg = 1u;
    const bool argPresent = PE_parse_boot_argn("garnet-iommu", &iommuArg, sizeof(iommuArg));

    IOMapper *sysMapper = garnet_dma::system_mapper_ptr_valid(rawPost) ? IOMapper::gSystem : nullptr;
    IOMapper *devMapper = pciDev ? IOMapper::copyMapperForDevice(pciDev) : nullptr;

    const garnet_dma::MapperPolicyDecision decision = garnet_dma::resolve_mapper_policy(
        argPresent, iommuArg, sysMapper != nullptr, devMapper != nullptr);

    gPolicy = decision;
    if (!decision.admitLoad) {
        if (devMapper != nullptr) {
            devMapper->release();
            devMapper = nullptr;
        }
        strlcpy(gMapperName, "refused", sizeof(gMapperName));
        DMAMAP_LOG("FAIL-CLOSED: garnet-iommu=0 specified while AppleVTD IOMapper is active "
                   "(sys=%u dev=%u) — refusing physical DMA bypass",
                   sysMapper != nullptr ? 1u : 0u,
                   decision.domainBound ? 1u : 0u);
        return kIOReturnNotPermitted;
    }

    IOMapper *chosen = nullptr;
    if (devMapper != nullptr) {
        chosen = devMapper; // Already holds +1 retain from copyMapperForDevice().
    } else if (sysMapper != nullptr) {
        sysMapper->retain();
        chosen = sysMapper;
    }

    gActiveMapper = chosen;

    if (chosen != nullptr) {
        const OSMetaClass *mc = chosen->getMetaClass();
        const char *cls = (mc && mc->getClassName()) ? mc->getClassName() : "IOMapper";
        strlcpy(gMapperName, cls, sizeof(gMapperName));
    } else {
        strlcpy(gMapperName, "none", sizeof(gMapperName));
    }

    DMAMAP_LOG("init: mode=%s active=%u domainBound=%u mapper=%s ramtopGuard=%u",
               garnet_dma::mapper_mode_name(decision.mode),
               decision.iommuActive ? 1u : 0u,
               decision.domainBound ? 1u : 0u,
               gMapperName,
               decision.useRamtop ? 1u : 0u);
    return kIOReturnSuccess;
#else
    (void)pciDev;
    gPolicy = garnet_dma::resolve_mapper_policy(false, 1u, false, false);
    return kIOReturnSuccess;
#endif
}

void dma_mapper_teardown() {
#ifdef KERNEL
    if (gActiveMapper != nullptr) {
        gActiveMapper->release();
        gActiveMapper = nullptr;
    }
#endif
    gPolicy = garnet_dma::MapperPolicyDecision {};
    gMapperName[0] = 'n'; gMapperName[1] = 'o'; gMapperName[2] = 'n'; gMapperName[3] = 'e'; gMapperName[4] = '\0';
}

bool dma_mapper_is_active() {
    return gPolicy.iommuActive;
}

bool dma_mapper_is_domain_bound() {
    return gPolicy.domainBound;
}

bool dma_mapper_use_ramtop() {
    return gPolicy.useRamtop;
}

garnet_dma::DmaMapperMode dma_mapper_mode() {
    return gPolicy.mode;
}

const char *dma_mapper_name() {
    return gMapperName;
}

uint64_t dma_mapper_s3_epoch() {
    return __atomic_load_n(&gS3Epoch, __ATOMIC_ACQUIRE);
}

uint64_t dma_mapper_bump_s3_epoch() {
    return __atomic_add_fetch(&gS3Epoch, 1ull, __ATOMIC_ACQ_REL);
}

kern_return_t GarnetDmaMapping::mapContiguous(IOMemoryDescriptor *md,
                                              uint64_t bytes,
                                              uint64_t alignment,
                                              uint8_t addressBits) {
    if (prepared) {
        return kIOReturnBusy;
    }
    if (!md || bytes == 0ull) {
        return kIOReturnBadArgument;
    }
    if (alignment < garnet_dma::kGpuPageSize) {
        alignment = garnet_dma::kGpuPageSize;
    }
    if ((alignment & (alignment - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }

#ifdef KERNEL
    const bool iommuActive = dma_mapper_is_active();
    IOMapper *mapper = effective_mapper();

    // Strictly fail closed when AppleVTD is active but mapper could not be resolved.
    if (iommuActive && mapper == nullptr) {
        return kIOReturnNotReady;
    }

    IODMACommand *dma = IODMACommand::withSpecification(
        kIODMACommandOutputHost64,
        addressBits,
        0,
        IODMACommand::kMapped,
        0,
        static_cast<UInt32>(alignment),
        mapper,
        nullptr);
    if (!dma) {
        return kIOReturnNoMemory;
    }

    kern_return_t kr = dma->setMemoryDescriptor(md, false);
    if (kr != kIOReturnSuccess) {
        dma->release();
        return kr;
    }

    kr = dma->prepare(0, bytes);
    if (kr != kIOReturnSuccess) {
        (void)dma->clearMemoryDescriptor(false);
        dma->release();
        return kr;
    }

    UInt64 offset = 0;
    IODMACommand::Segment64 seg {};
    UInt32 numSegs = 1;
    kr = dma->gen64IOVMSegments(&offset, &seg, &numSegs);
    if (kr != kIOReturnSuccess || numSegs != 1 || offset < bytes ||
        !garnet_dma::validate_dma_segment(seg.fIOVMAddr, seg.fLength, bytes, alignment, addressBits)) {
        (void)dma->complete();
        (void)dma->clearMemoryDescriptor(false);
        dma->release();
        return (kr != kIOReturnSuccess) ? kr : kIOReturnNotAligned;
    }

    // Physical EFI ramtop guard applies ONLY when AppleVTD is inactive (raw DRAM
    // physical addresses). Under AppleVTD, seg.fIOVMAddr is a DRHD IOVA.
    if (dma_mapper_use_ramtop() && !sysmem_ramtop_range_allowed(seg.fIOVMAddr, bytes)) {
        (void)dma->complete();
        (void)dma->clearMemoryDescriptor(false);
        dma->release();
        return kIOReturnNotPermitted;
    }

    // Keep IODMACommand persistently prepared until GarnetDmaMapping::release().
    cmd            = dma;
    pages          = nullptr;
    pageCount      = 0u;
    pageAllocCap   = 0u;
    contiguousIova = seg.fIOVMAddr;
    mappedBytes    = bytes;
    s3Epoch        = dma_mapper_s3_epoch();
    iommuMapped    = iommuActive;
    prepared       = true;

    __atomic_add_fetch(&gActiveMappings, 1ull, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gActiveBytes, bytes, __ATOMIC_RELAXED);
    return kIOReturnSuccess;
#else
    (void)addressBits;
    return kIOReturnUnsupported;
#endif
}

kern_return_t GarnetDmaMapping::mapScatterGather(IOMemoryDescriptor *md,
                                                 uint64_t offsetBytes,
                                                 uint64_t bytes,
                                                 uint8_t addressBits,
                                                 bool checkPciBars,
                                                 const rdna4native::s1c::PciBar *pciBars,
                                                 uint32_t pciBarCount,
                                                 uint64_t dramTop) {
    if (prepared) {
        return kIOReturnBusy;
    }
    if (!md || bytes == 0ull) {
        return kIOReturnBadArgument;
    }

    const uint64_t subPageOff = offsetBytes & (garnet_dma::kGpuPageSize - 1ull);
    if (bytes > UINT64_MAX - subPageOff ||
        subPageOff + bytes > UINT64_MAX - (garnet_dma::kGpuPageSize - 1ull)) {
        return kIOReturnBadArgument;
    }
    const uint64_t spanBytes  = (subPageOff + bytes + garnet_dma::kGpuPageSize - 1ull) &
                                ~(garnet_dma::kGpuPageSize - 1ull);
    const uint64_t nPages64   = spanBytes >> garnet_dma::kGpuPageShift;
    if (nPages64 == 0ull || nPages64 > 0xFFFFFFFFull) {
        return kIOReturnBadArgument;
    }
    const uint32_t maxPages = static_cast<uint32_t>(nPages64);

#ifdef KERNEL
    const bool iommuActive = dma_mapper_is_active();
    IOMapper *mapper = effective_mapper();
    if (iommuActive && mapper == nullptr) {
        return kIOReturnNotReady;
    }

    uint64_t *pageArr = static_cast<uint64_t *>(
        IOMalloc(static_cast<size_t>(maxPages) * sizeof(uint64_t)));
    if (!pageArr) {
        return kIOReturnNoMemory;
    }

    IODMACommand *dma = IODMACommand::withSpecification(
        kIODMACommandOutputHost64,
        addressBits,
        0,
        IODMACommand::kMapped,
        0,
        1,
        mapper,
        nullptr);
    if (!dma) {
        IOFree(pageArr, static_cast<size_t>(maxPages) * sizeof(uint64_t));
        return kIOReturnNoMemory;
    }

    kern_return_t kr = dma->setMemoryDescriptor(md, false);
    if (kr != kIOReturnSuccess) {
        dma->release();
        IOFree(pageArr, static_cast<size_t>(maxPages) * sizeof(uint64_t));
        return kr;
    }

    kr = dma->prepare(offsetBytes, bytes);
    if (kr != kIOReturnSuccess) {
        (void)dma->clearMemoryDescriptor(false);
        dma->release();
        IOFree(pageArr, static_cast<size_t>(maxPages) * sizeof(uint64_t));
        return kr;
    }

    // Generate all IOVM segments in bounded stack batches and expand into page-aligned IOVAs.
    UInt64 curOff = 0;
    uint32_t totalPages = 0u;
    uint64_t remaining = bytes;
    while (remaining > 0ull) {
        IODMACommand::Segment64 rawSegs[kSegBatchCap] {};
        UInt32 segCount = kSegBatchCap;
        const UInt64 prevOff = curOff;
        kr = dma->gen64IOVMSegments(&curOff, rawSegs, &segCount);
        if (kr != kIOReturnSuccess || segCount == 0u || curOff <= prevOff) {
            (void)dma->complete();
            (void)dma->clearMemoryDescriptor(false);
            dma->release();
            IOFree(pageArr, static_cast<size_t>(maxPages) * sizeof(uint64_t));
            return (kr != kIOReturnSuccess) ? kr : kIOReturnNotReadable;
        }
        const uint64_t batchBytes = curOff - prevOff;
        const uint64_t expectBatch = (batchBytes < remaining) ? batchBytes : remaining;

        garnet_dma::DmaSegment pureSegs[kSegBatchCap] {};
        for (UInt32 i = 0u; i < segCount; ++i) {
            pureSegs[i].addr = rawSegs[i].fIOVMAddr;
            pureSegs[i].len  = rawSegs[i].fLength;
        }

        uint32_t batchPages = 0u;
        const garnet_dma::SegmentExpandStatus st = garnet_dma::expand_segments_to_pages(
            pureSegs, segCount, expectBatch, addressBits,
            pageArr + totalPages, maxPages - totalPages, &batchPages);
        if (st != garnet_dma::SegmentExpandStatus::Ok) {
            (void)dma->complete();
            (void)dma->clearMemoryDescriptor(false);
            dma->release();
            IOFree(pageArr, static_cast<size_t>(maxPages) * sizeof(uint64_t));
            return (st == garnet_dma::SegmentExpandStatus::AddressOutOfCap)
                       ? kIOReturnNotPermitted
                       : kIOReturnNotAligned;
        }
        totalPages += batchPages;
        remaining -= expectBatch;
    }

    if (totalPages == 0u || totalPages > maxPages) {
        (void)dma->complete();
        (void)dma->clearMemoryDescriptor(false);
        dma->release();
        IOFree(pageArr, static_cast<size_t>(maxPages) * sizeof(uint64_t));
        return kIOReturnNotAligned;
    }

    // Physical DRAM / PCI-BAR security checks apply ONLY when AppleVTD is inactive.
    // Under AppleVTD, pageArr[] contains DRHD-validated IOVAs already bounded to 44-bit DMA space.
    if (dma_mapper_use_ramtop()) {
        const bool hasEfi = (sysmem_ramtop_derived_or_zero() != 0ull);
        if (checkPciBars && pciBars != nullptr && pciBarCount > 0u) {
            const uint64_t firstBad = rdna4native::s1c::import_first_refused(
                pageArr, totalPages, pciBars, pciBarCount, dramTop);
            if (firstBad < totalPages) {
                const uint64_t badPa = pageArr[firstBad];
                const uint32_t verdict = rdna4native::s1c::import_page_verdict(
                    badPa, pciBars, pciBarCount, dramTop);
                uint64_t seq = 0ull;
                if (should_log_sg_refuse(&seq)) {
                    DMAMAP_LOG("mapScatterGather: refused page[%u/%u] pa=%#llx dramTop=%#llx efi=%u reason=%s (count=%llu)",
                               static_cast<unsigned>(firstBad), totalPages,
                               static_cast<unsigned long long>(badPa),
                               static_cast<unsigned long long>(dramTop),
                               hasEfi ? 1u : 0u,
                               import_verdict_name(verdict),
                               static_cast<unsigned long long>(seq));
                }
                (void)dma->complete();
                (void)dma->clearMemoryDescriptor(false);
                dma->release();
                IOFree(pageArr, static_cast<size_t>(maxPages) * sizeof(uint64_t));
                return kIOReturnNotPermitted;
            }
        }
        for (uint32_t i = 0u; i < totalPages; ++i) {
            const uint64_t pa = pageArr[i];
            const char *refuseReason = nullptr;
            if (hasEfi) {
                if (!sysmem_ramtop_range_allowed(pa, garnet_dma::kGpuPageSize)) {
                    if (pa >= RDNA4_RT_FIXED_MMIO_LO && pa < RDNA4_RT_HOLE_HI) {
                        refuseReason = "fixed_mmio";
                    } else if (pa >= RDNA4_RT_DMA_CEILING) {
                        refuseReason = "above_dma_ceiling";
                    } else if (dramTop != 0ull && pa >= dramTop) {
                        refuseReason = "above_dram_top";
                    } else {
                        refuseReason = "outside_efi_ram";
                    }
                } else if (dramTop != 0ull && pa >= dramTop) {
                    refuseReason = "above_dram_top";
                }
            } else if (dramTop != 0ull) {
                const uint32_t rv = rdna4_rt_refuse(pa, dramTop);
                if (rv == RDNA4_RT_REFUSE_HOLE) {
                    refuseReason = "fixed_mmio";
                } else if (rv == RDNA4_RT_REFUSE_TOP) {
                    refuseReason = "above_dram_top";
                }
            }
            if (refuseReason != nullptr) {
                uint64_t seq = 0ull;
                if (should_log_sg_refuse(&seq)) {
                    DMAMAP_LOG("mapScatterGather: refused page[%u/%u] pa=%#llx dramTop=%#llx efi=%u reason=%s (count=%llu)",
                               i, totalPages,
                               static_cast<unsigned long long>(pa),
                               static_cast<unsigned long long>(dramTop),
                               hasEfi ? 1u : 0u,
                               refuseReason,
                               static_cast<unsigned long long>(seq));
                }
                (void)dma->complete();
                (void)dma->clearMemoryDescriptor(false);
                dma->release();
                IOFree(pageArr, static_cast<size_t>(maxPages) * sizeof(uint64_t));
                return kIOReturnNotPermitted;
            }
        }
    }

    cmd            = dma;
    pages          = pageArr;
    pageCount      = totalPages;
    pageAllocCap   = maxPages;
    contiguousIova = pageArr[0];
    mappedBytes    = bytes;
    s3Epoch        = dma_mapper_s3_epoch();
    iommuMapped    = iommuActive;
    prepared       = true;

    __atomic_add_fetch(&gActiveMappings, 1ull, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gActiveBytes, bytes, __ATOMIC_RELAXED);
    return kIOReturnSuccess;
#else
    (void)addressBits;
    (void)checkPciBars;
    (void)pciBars;
    (void)pciBarCount;
    (void)dramTop;
    return kIOReturnUnsupported;
#endif
}

void GarnetDmaMapping::release(bool quarantine) {
    if (!prepared && !cmd && !pages) {
        *this = GarnetDmaMapping {};
        return;
    }

    const uint64_t bytes = mappedBytes;
    if (prepared) {
        uint64_t curM = __atomic_load_n(&gActiveMappings, __ATOMIC_RELAXED);
        while (curM > 0ull &&
               !__atomic_compare_exchange_n(&gActiveMappings, &curM, curM - 1ull,
                                            true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        uint64_t curB = __atomic_load_n(&gActiveBytes, __ATOMIC_RELAXED);
        while (curB > 0ull) {
            const uint64_t next = (curB >= bytes) ? (curB - bytes) : 0ull;
            if (__atomic_compare_exchange_n(&gActiveBytes, &curB, next,
                                            true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
        }
    }

    if (quarantine) {
        // GPU HUNG or TLB invalidation failed: retain IODMACommand and page array
        // in quarantine until reboot so active GPU DMA can never trigger DMAR UAF.
        __atomic_add_fetch(&gQuarMappings, 1ull, __ATOMIC_RELAXED);
        __atomic_add_fetch(&gQuarBytes, bytes, __ATOMIC_RELAXED);
        *this = GarnetDmaMapping {};
        return;
    }

#ifdef KERNEL
    if (cmd) {
        (void)cmd->complete();
        (void)cmd->clearMemoryDescriptor(false);
        cmd->release();
    }
    if (pages && pageAllocCap > 0u) {
        IOFree(pages, static_cast<size_t>(pageAllocCap) * sizeof(uint64_t));
    }
#endif
    *this = GarnetDmaMapping {};
}

// ---- Telemetry Implementation ----

void dma_telemetry_reset() {
    __atomic_store_n(&gReadbackCount, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&gReadbackFail, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&gDirectIovaCount, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&gBounceFallback, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&gTlbFlushCount, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&gTlbFlushSkipped, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&gVmFaultCount, 0ull, __ATOMIC_RELAXED);
#ifdef KERNEL
    ensure_telem_lock();
    if (IOLock *lk = __atomic_load_n(&gTelemLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        gSdmaLatency.reset();
        gCpuLatency.reset();
        IOLockUnlock(lk);
        return;
    }
#endif
    gSdmaLatency.reset();
    gCpuLatency.reset();
}

void dma_telemetry_note_readback(bool ok, bool usedBounce) {
    __atomic_add_fetch(&gReadbackCount, 1ull, __ATOMIC_RELAXED);
    if (!ok) {
        __atomic_add_fetch(&gReadbackFail, 1ull, __ATOMIC_RELAXED);
    } else if (usedBounce) {
        __atomic_add_fetch(&gBounceFallback, 1ull, __ATOMIC_RELAXED);
    } else {
        __atomic_add_fetch(&gDirectIovaCount, 1ull, __ATOMIC_RELAXED);
    }
}

void dma_telemetry_note_sdma_copy_ns(uint64_t ns) {
#ifdef KERNEL
    if (IOLock *lk = __atomic_load_n(&gTelemLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        gSdmaLatency.record(ns);
        IOLockUnlock(lk);
        return;
    }
#endif
    gSdmaLatency.record(ns);
}

void dma_telemetry_note_cpu_copy_ns(uint64_t ns) {
#ifdef KERNEL
    if (IOLock *lk = __atomic_load_n(&gTelemLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        gCpuLatency.record(ns);
        IOLockUnlock(lk);
        return;
    }
#endif
    gCpuLatency.record(ns);
}

void dma_telemetry_note_tlb_flush() {
    __atomic_add_fetch(&gTlbFlushCount, 1ull, __ATOMIC_RELAXED);
}

void dma_telemetry_note_tlb_flush_skipped() {
    __atomic_add_fetch(&gTlbFlushSkipped, 1ull, __ATOMIC_RELAXED);
}

void dma_telemetry_note_vm_fault() {
    __atomic_add_fetch(&gVmFaultCount, 1ull, __ATOMIC_RELAXED);
}

void dma_telemetry_update_cache_stats(uint64_t lruHits, uint64_t lruMisses,
                                      uint64_t lruEvictions, uint64_t lruCachedBytes,
                                      uint32_t lruCachedEntries,
                                      uint32_t gartSlotsTotal, uint32_t gartSlotsInUse) {
    __atomic_store_n(&gLruHits, lruHits, __ATOMIC_RELAXED);
    __atomic_store_n(&gLruMisses, lruMisses, __ATOMIC_RELAXED);
    __atomic_store_n(&gLruEvictions, lruEvictions, __ATOMIC_RELAXED);
    __atomic_store_n(&gLruCachedBytes, lruCachedBytes, __ATOMIC_RELAXED);
    __atomic_store_n(&gLruCachedEntries, lruCachedEntries, __ATOMIC_RELAXED);
    __atomic_store_n(&gGartSlotsTotal, gartSlotsTotal, __ATOMIC_RELAXED);
    __atomic_store_n(&gGartSlotsInUse, gartSlotsInUse, __ATOMIC_RELAXED);
}

void dma_telemetry_snapshot(garnet_dma::DmaTelemetrySnapshot *out) {
    if (!out) return;
    *out = garnet_dma::DmaTelemetrySnapshot {};
    out->dmaMapperActive     = gPolicy.iommuActive ? 1u : 0u;
    out->iommuDomainBound    = gPolicy.domainBound ? 1u : 0u;
    out->iommuMode           = static_cast<uint32_t>(gPolicy.mode);
    out->s3Epoch             = static_cast<uint32_t>(__atomic_load_n(&gS3Epoch, __ATOMIC_ACQUIRE));
    out->activeMappings      = __atomic_load_n(&gActiveMappings, __ATOMIC_RELAXED);
    out->activeMappedBytes   = __atomic_load_n(&gActiveBytes, __ATOMIC_RELAXED);
    out->quarantinedMappings = __atomic_load_n(&gQuarMappings, __ATOMIC_RELAXED);
    out->quarantinedBytes    = __atomic_load_n(&gQuarBytes, __ATOMIC_RELAXED);
    out->readbackCount       = __atomic_load_n(&gReadbackCount, __ATOMIC_RELAXED);
    out->readbackFail        = __atomic_load_n(&gReadbackFail, __ATOMIC_RELAXED);
    out->directIovaCount     = __atomic_load_n(&gDirectIovaCount, __ATOMIC_RELAXED);
    out->bounceFallbackCount = __atomic_load_n(&gBounceFallback, __ATOMIC_RELAXED);
    out->tlbFlushCount       = __atomic_load_n(&gTlbFlushCount, __ATOMIC_RELAXED);
    out->tlbFlushSkipped     = __atomic_load_n(&gTlbFlushSkipped, __ATOMIC_RELAXED);
    out->vmFaultCount        = __atomic_load_n(&gVmFaultCount, __ATOMIC_RELAXED);
    out->lruHits             = __atomic_load_n(&gLruHits, __ATOMIC_RELAXED);
    out->lruMisses           = __atomic_load_n(&gLruMisses, __ATOMIC_RELAXED);
    out->lruEvictions        = __atomic_load_n(&gLruEvictions, __ATOMIC_RELAXED);
    out->lruCachedBytes      = __atomic_load_n(&gLruCachedBytes, __ATOMIC_RELAXED);
    out->lruCachedEntries    = __atomic_load_n(&gLruCachedEntries, __ATOMIC_RELAXED);
    out->gartSlotsTotal      = __atomic_load_n(&gGartSlotsTotal, __ATOMIC_RELAXED);
    out->gartSlotsInUse      = __atomic_load_n(&gGartSlotsInUse, __ATOMIC_RELAXED);

#ifdef KERNEL
    if (IOLock *lk = __atomic_load_n(&gTelemLock, __ATOMIC_ACQUIRE)) {
        IOLockLock(lk);
        out->sdmaCopyNsTotal = gSdmaLatency.totalNs;
        gSdmaLatency.quantiles(&out->sdmaCopyP50Ns, &out->sdmaCopyP95Ns);
        out->cpuCopyNsTotal = gCpuLatency.totalNs;
        gCpuLatency.quantiles(&out->cpuCopyP50Ns, &out->cpuCopyP95Ns);
        IOLockUnlock(lk);
        return;
    }
#endif
    out->sdmaCopyNsTotal = gSdmaLatency.totalNs;
    gSdmaLatency.quantiles(&out->sdmaCopyP50Ns, &out->sdmaCopyP95Ns);
    out->cpuCopyNsTotal = gCpuLatency.totalNs;
    gCpuLatency.quantiles(&out->cpuCopyP50Ns, &out->cpuCopyP95Ns);
}

} // namespace amdgpu
