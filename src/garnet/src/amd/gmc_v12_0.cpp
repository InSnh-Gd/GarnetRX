// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/gmc_v12_0.cpp) with Garnet ReBAR dual-pool allocator, dynamic
// PDB0 geometry, GFX12 PRT PTE flags, and TLB83 bounded spin-poll invalidation.

#include "amdgpu_gmc.h"

#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include <kern/clock.h>
#include <mach/mach_time.h>

#include "amdgpu_field_defs.h"
#include "amdgpu_log.h"
#include "amdgpu_smu.h"
#include "garnet_dma_mapper.h"
#include "garnet_vram_slab.hpp"
#include "rebar_pure.h"

namespace amdgpu {

constexpr uint64_t kGMCGartPTVRAMOffset    = 0x00700000ULL;
constexpr uint32_t kGMCGartPTBytes         = 2u * 1024u * 1024u; // 262144 PTEs = 1 GiB GART
constexpr uint64_t kGMCScratchVRAMOffset   = 0x00900000ULL;
constexpr uint64_t kGMCPDB0VRAMOffset      = 0x00901000ULL;
constexpr uint64_t kGMCPDB0Bytes           = 4096ULL;
constexpr uint64_t kGMCVRAMAllocOffset     = 0x01800000ULL; // 24 MiB above vramBase
constexpr uint64_t kGARTInitialSize        = 1024ULL << 20; // 1 GiB VMID 0 GART

static_assert(kGMCVRAMAllocOffset == rdna4rebar::kVisAllocOffset,
              "VRAM allocator offset must match rebar_pure::kVisAllocOffset");

// PDE/PTE bit layout helpers (GFX12 / RDNA4)
uint64_t gmc_vm_pte_flags(uint64_t flags, bool prt) {
    if (prt) {
        return (flags & ~PTEFlags::VALID) | PTEFlags::PRT_LEAF;
    }
    return flags;
}

static inline uint64_t gmc_vram_walker_pa(uint64_t mcAddr, uint64_t vramStart,
                                          uint64_t vramBaseOffset) {
    return (mcAddr - vramStart) + vramBaseOffset;
}

// ---- Switch 83 TLB spin-poll state & helpers ----
volatile uint32_t gTlb83On { RDNA4_TLB83_OFF };
IOLock *gTlb83Lock { nullptr };
rdna4_tlb83_stats gTlb83S {};

static uint64_t tlb83_now_us(void *)
{
    uint64_t ns = 0ull;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ull;
}

struct Tlb83IoCtx {
    const DeviceContext *dev;
    uint32_t             ackReg;
};

static uint32_t tlb83_rd(void *c) {
    const auto *ctx = static_cast<const Tlb83IoCtx *>(c);
    return RREG32(*ctx->dev, ctx->ackReg);
}

static void tlb83_delay1(void *) {
    IODelay(1);
}

static void tlb83_sleep1(void *) {
    IOSleep(1);
}

static void tlb83_note_off(uint64_t t0, bool acked) {
    const uint64_t t1 = tlb83_now_us(nullptr);
    const uint64_t wait_us = t1 >= t0 ? t1 - t0 : 0ull;
    rdna4_tlb83_note_off(&gTlb83S, acked ? 1u : 0u, wait_us);
}

static __attribute__((noinline)) bool tlb83_request_and_wait(
    const DeviceContext &dev, uint32_t req_reg, uint32_t req,
    uint32_t ack_reg, uint32_t expected, uint32_t *value)
{
    Tlb83IoCtx ioCtx { &dev, ack_reg };
    rdna4_tlb83_io io { &ioCtx, tlb83_rd, tlb83_now_us, tlb83_delay1, tlb83_sleep1 };
    rdna4_tlb83_res res {};
    uint32_t contended = 0u;
    const uint64_t t0 = tlb83_now_us(nullptr);

    IOLock *const lk = gTlb83Lock;
    if (lk && !IOLockTryLock(lk)) { contended = 1u; IOLockLock(lk); }
    WREG32(dev, req_reg, req);
    rdna4_tlb83_poll(&io, expected, expected, RDNA4_TLB83_TIMEOUT_US, &res);
    if (lk) IOLockUnlock(lk);

    const uint64_t t1 = tlb83_now_us(nullptr);
    const uint64_t wait_us = t1 >= t0 ? t1 - t0 : 0ull;
    rdna4_tlb83_note_on(&gTlb83S, &res, wait_us, contended);
    *value = res.value;
    return res.ok != 0u;
}

// ---- MC aperture discovery & ReBAR dual-pool initialization ----

kern_return_t
gmc_mc_init(DeviceContext &dev, GMCContext &gmc)
{
    if (gmc.inited) return kIOReturnSuccess;
    if (!dev.ip.isResolved(IPBlock::MMHUB)) return kIOReturnNotReady;

    uint64_t realVram = dev.vramSizeBytes;
    if (realVram == 0ull) {
        const uint32_t vramMB = RREG32_abs(dev, BootstrapRegs::RCC_CONFIG_MEMSIZE);
        if (vramMB == 0u || vramMB == 0xFFFFFFFFu) {
            GMC_LOG("mc_init: invalid RCC_CONFIG_MEMSIZE %#x", vramMB);
            return kIOReturnNotReady;
        }
        realVram = static_cast<uint64_t>(vramMB) << 20;
    }
    gmc.real_vram_size = realVram;
    gmc.visible_vram_size = rdna4rebar::visible_size(dev.vramLimit, dev.bar0Size, gmc.real_vram_size, kFallbackVisibleVRAM);

    const uint32_t mmhubBase = dev.ip.get(IPBlock::MMHUB);
    const uint32_t fbBaseRaw = RREG32(dev, mmhubBase + MMHUBRegs::MMMC_VM_FB_LOCATION_BASE);
    const uint32_t fbOffRaw  = RREG32(dev, mmhubBase + MMHUBRegs::MMMC_VM_FB_OFFSET);
    if (fbBaseRaw == 0xFFFFFFFFu || fbOffRaw == 0xFFFFFFFFu) {
        return kIOReturnNotReady;
    }

    const uint64_t vramStart =
        static_cast<uint64_t>(fbBaseRaw & MMHUBRegs::kFBBaseMask) << MMHUBRegs::kFBBaseShift;
    const uint64_t vramBaseOff = static_cast<uint64_t>(fbOffRaw) << 24;

    gmc.vram_start       = vramStart;
    gmc.vram_end         = vramStart + gmc.real_vram_size - 1ull;
    gmc.fb_start         = gmc.vram_start;
    gmc.fb_end           = gmc.vram_end;
    gmc.vram_base_offset = vramBaseOff;

    // Place 256 MiB GART on the next 8 GiB PDB0 boundary above VRAM.
    constexpr uint64_t kPdb0Span = 8ULL << 30;
    const uint64_t alignedVram = (gmc.real_vram_size + kPdb0Span - 1ull) & ~(kPdb0Span - 1ull);
    gmc.gart_size  = kGARTInitialSize;
    gmc.gart_start = gmc.vram_start + alignedVram;
    gmc.gart_end   = gmc.gart_start + gmc.gart_size - 1ull;

    gmc.num_level  = 3u;
    gmc.block_size = 9u;
    gmc.max_pfn    = (1ULL << 48) >> 12;

    gmc.agp_start  = 0xFFFFFFFFFFFFULL;
    gmc.agp_end    = 0ULL;
    gmc.agp_size   = 0ULL;

    dev.vramMcBase = gmc.vram_start;
    gmc.inited     = true;

    GMC_LOG("mc_init: vram=%llu MiB visible=%llu MiB fb=[%#llx..%#llx] gart=[%#llx..%#llx] fb_off=%#llx",
            (unsigned long long)(gmc.real_vram_size >> 20),
            (unsigned long long)(gmc.visible_vram_size >> 20),
            (unsigned long long)gmc.vram_start, (unsigned long long)gmc.vram_end,
            (unsigned long long)gmc.gart_start, (unsigned long long)gmc.gart_end,
            (unsigned long long)gmc.vram_base_offset);
    return kIOReturnSuccess;
}

kern_return_t
gmc_vram_alloc_init(DeviceContext &dev, GMCContext &gmc)
{
    if (!gmc.inited) return kIOReturnNotReady;
    if (gmc.vram_alloc.is_inited()) return kIOReturnSuccess;

    const rdna4rebar::Pools pools =
        rdna4rebar::pool_sizes(dev.vramBase, kGMCVRAMAllocOffset, dev.vramLimit, gmc.real_vram_size, kVramHiTotalReserve);
    const uint64_t alloc_size = pools.visSize;
    if (alloc_size == 0ull) return kIOReturnNoMemory;

    const uint64_t visOffset = dev.vramBase + kGMCVRAMAllocOffset;
    const uint64_t visBaseMc = gmc.vram_start + visOffset;
    void *visCpu = dev.bar0
        ? const_cast<uint8_t *>(dev.bar0) + visOffset
        : nullptr;
    gmc.vram_alloc.init(visBaseMc, alloc_size, visCpu);

    if (pools.hi) {
        gmc.vram_hi_base = pools.hiBase;
        gmc.vram_hi_size = pools.hiSize;
        gmc.vram_alloc_hi.init(gmc.vram_start + pools.hiBase, pools.hiSize, nullptr);
    } else {
        gmc.vram_hi_base = 0ull;
        gmc.vram_hi_size = 0ull;
    }

    GMC_LOG("vram_alloc_init: vis=%llu MiB @ mc=%#llx, hi=%llu MiB @ off=%#llx",
            (unsigned long long)(alloc_size >> 20),
            (unsigned long long)visBaseMc,
            (unsigned long long)(gmc.vram_hi_size >> 20),
            (unsigned long long)gmc.vram_hi_base);
    vram_slab_init(dev, gmc);
    return kIOReturnSuccess;
}

// ---- Hub offset initialization (MMHUB v4.1.0 & GFXHUB v12.0) ----

kern_return_t
gmc_mmhub_offsets_init(GMCContext &gmc)
{
    if (gmc.mmhub.inited) return kIOReturnSuccess;
    HubContext &h = gmc.mmhub;

    h.ip       = IPBlock::MMHUB;
    h.base_idx = 0;

    h.ctx0_pt_base_lo  = MMHUBRegs::MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_LO32;
    h.ctx0_pt_base_hi  = MMHUBRegs::MMVM_CONTEXT0_PAGE_TABLE_BASE_ADDR_HI32;
    h.ctx0_pt_start_lo = MMHUBRegs::MMVM_CONTEXT0_PAGE_TABLE_START_ADDR_LO32;
    h.ctx0_pt_start_hi = MMHUBRegs::MMVM_CONTEXT0_PAGE_TABLE_START_ADDR_HI32;
    h.ctx0_pt_end_lo   = MMHUBRegs::MMVM_CONTEXT0_PAGE_TABLE_END_ADDR_LO32;
    h.ctx0_pt_end_hi   = MMHUBRegs::MMVM_CONTEXT0_PAGE_TABLE_END_ADDR_HI32;
    h.ctx1_pt_start_lo = MMHUBRegs::MMVM_CONTEXT1_PAGE_TABLE_START_ADDR_LO32;
    h.ctx1_pt_start_hi = MMHUBRegs::MMVM_CONTEXT1_PAGE_TABLE_START_ADDR_HI32;
    h.ctx1_pt_end_lo   = MMHUBRegs::MMVM_CONTEXT1_PAGE_TABLE_END_ADDR_LO32;
    h.ctx1_pt_end_hi   = MMHUBRegs::MMVM_CONTEXT1_PAGE_TABLE_END_ADDR_HI32;

    h.ctx0_cntl = MMHUBRegs::MMVM_CONTEXT0_CNTL;
    h.ctx1_cntl = MMHUBRegs::MMVM_CONTEXT1_CNTL;

    h.vm_l2_cntl  = MMHUBRegs::MMVM_L2_CNTL;
    h.vm_l2_cntl2 = MMHUBRegs::MMVM_L2_CNTL2;
    h.vm_l2_cntl3 = MMHUBRegs::MMVM_L2_CNTL3;
    h.vm_l2_cntl4 = MMHUBRegs::MMVM_L2_CNTL4;
    h.vm_l2_cntl5 = MMHUBRegs::MMVM_L2_CNTL5;
    h.vm_l2_bank_select_reserved_cid2 = 0u;

    h.vm_l2_protection_fault_cntl            = MMHUBRegs::MMVM_L2_PROTECTION_FAULT_CNTL;
    h.vm_l2_protection_fault_cntl2           = MMHUBRegs::MMVM_L2_PROTECTION_FAULT_CNTL2;
    h.vm_l2_protection_fault_status          = MMHUBRegs::MMVM_L2_PROTECTION_FAULT_STATUS;
    h.vm_l2_protection_fault_addr_lo         = MMHUBRegs::MMVM_L2_PROTECTION_FAULT_ADDR_LO32;
    h.vm_l2_protection_fault_addr_hi         = MMHUBRegs::MMVM_L2_PROTECTION_FAULT_ADDR_HI32;
    h.vm_l2_protection_fault_default_addr_lo = MMHUBRegs::MMVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_LO32;
    h.vm_l2_protection_fault_default_addr_hi = MMHUBRegs::MMVM_L2_PROTECTION_FAULT_DEFAULT_ADDR_HI32;

    h.vm_l2_context1_identity_aperture_low_lo  = MMHUBRegs::MMVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_LO32;
    h.vm_l2_context1_identity_aperture_low_hi  = MMHUBRegs::MMVM_L2_CONTEXT1_IDENTITY_APERTURE_LOW_ADDR_HI32;
    h.vm_l2_context1_identity_aperture_high_lo = MMHUBRegs::MMVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_LO32;
    h.vm_l2_context1_identity_aperture_high_hi = MMHUBRegs::MMVM_L2_CONTEXT1_IDENTITY_APERTURE_HIGH_ADDR_HI32;
    h.vm_l2_context_identity_physical_offset_lo = MMHUBRegs::MMVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_LO32;
    h.vm_l2_context_identity_physical_offset_hi = MMHUBRegs::MMVM_L2_CONTEXT_IDENTITY_PHYSICAL_OFFSET_HI32;

    h.vm_mc_vm_fb_location_base        = MMHUBRegs::MMMC_VM_FB_LOCATION_BASE;
    h.vm_mc_vm_fb_location_top         = MMHUBRegs::MMMC_VM_FB_LOCATION_TOP;
    h.vm_mc_vm_fb_offset               = MMHUBRegs::MMMC_VM_FB_OFFSET;
    h.vm_mc_vm_agp_top                 = MMHUBRegs::MMMC_VM_AGP_TOP;
    h.vm_mc_vm_agp_bot                 = MMHUBRegs::MMMC_VM_AGP_BOT;
    h.vm_mc_vm_agp_base                = MMHUBRegs::MMMC_VM_AGP_BASE;
    h.vm_system_aperture_low_addr      = MMHUBRegs::MMMC_VM_SYSTEM_APERTURE_LOW_ADDR;
    h.vm_system_aperture_high_addr     = MMHUBRegs::MMMC_VM_SYSTEM_APERTURE_HIGH_ADDR;
    h.vm_system_aperture_default_addr_lo = MMHUBRegs::MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_LSB;
    h.vm_system_aperture_default_addr_hi = MMHUBRegs::MMMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR_MSB;
    h.vm_mc_vm_mx_l1_tlb_cntl          = MMHUBRegs::MMMC_VM_MX_L1_TLB_CNTL;

    h.vm_invalidate_eng0_sem           = MMHUBRegs::MMVM_INVALIDATE_ENG0_SEM;
    h.vm_invalidate_eng0_req           = MMHUBRegs::MMVM_INVALIDATE_ENG0_REQ;
    h.vm_invalidate_eng0_ack           = MMHUBRegs::MMVM_INVALIDATE_ENG0_ACK;
    h.vm_invalidate_eng0_addr_range_lo = MMHUBRegs::MMVM_INVALIDATE_ENG0_ADDR_RANGE_LO32;
    h.vm_invalidate_eng0_addr_range_hi = MMHUBRegs::MMVM_INVALIDATE_ENG0_ADDR_RANGE_HI32;

    h.ctx_distance      = 1u;
    h.ctx_addr_distance = 2u;
    h.eng_distance      = 1u;
    h.eng_addr_distance = 2u;
    h.inited            = true;
    return kIOReturnSuccess;
}

kern_return_t
gmc_gfxhub_offsets_init(GMCContext &gmc)
{
    if (gmc.gfxhub.inited) return kIOReturnSuccess;
    HubContext &h = gmc.gfxhub;

    h.ip       = IPBlock::GC;
    h.base_idx = 0;

    h.ctx0_pt_base_lo  = 0x168Fu;
    h.ctx0_pt_base_hi  = 0x1690u;
    h.ctx0_pt_start_lo = 0x16AFu;
    h.ctx0_pt_start_hi = 0x16B0u;
    h.ctx0_pt_end_lo   = 0x16CFu;
    h.ctx0_pt_end_hi   = 0x16D0u;
    h.ctx1_pt_start_lo = 0x16B1u;
    h.ctx1_pt_start_hi = 0x16B2u;
    h.ctx1_pt_end_lo   = 0x16D1u;
    h.ctx1_pt_end_hi   = 0x16D2u;

    h.ctx0_cntl = 0x1624u;
    h.ctx1_cntl = 0x1625u;

    h.vm_l2_cntl  = 0x15C4u;
    h.vm_l2_cntl2 = 0x15C5u;
    h.vm_l2_cntl3 = 0x15C6u;
    h.vm_l2_cntl4 = 0x15DDu;
    h.vm_l2_cntl5 = 0x15E3u;

    h.vm_l2_protection_fault_cntl            = 0x15CCu;
    h.vm_l2_protection_fault_cntl2           = 0x15CDu;
    h.vm_l2_protection_fault_status          = 0x15D0u;
    h.vm_l2_protection_fault_addr_lo         = 0x15D2u;
    h.vm_l2_protection_fault_addr_hi         = 0x15D3u;
    h.vm_l2_protection_fault_default_addr_lo = 0x15D4u;
    h.vm_l2_protection_fault_default_addr_hi = 0x15D5u;

    h.vm_l2_context1_identity_aperture_low_lo  = 0x15D7u;
    h.vm_l2_context1_identity_aperture_low_hi  = 0x15D8u;
    h.vm_l2_context1_identity_aperture_high_lo = 0x15D9u;
    h.vm_l2_context1_identity_aperture_high_hi = 0x15DAu;
    h.vm_l2_context_identity_physical_offset_lo = 0x15DBu;
    h.vm_l2_context_identity_physical_offset_hi = 0x15DCu;

    h.vm_mc_vm_fb_location_base        = 0x1614u;
    h.vm_mc_vm_fb_location_top         = 0x1615u;
    h.vm_mc_vm_fb_offset               = 0x15A7u;
    h.vm_mc_vm_agp_top                 = 0x1616u;
    h.vm_mc_vm_agp_bot                 = 0x1617u;
    h.vm_mc_vm_agp_base                = 0x1618u;
    h.vm_system_aperture_low_addr      = 0x1619u;
    h.vm_system_aperture_high_addr     = 0x161Au;
    h.vm_system_aperture_default_addr_lo = 0x15A8u;
    h.vm_system_aperture_default_addr_hi = 0x15A9u;
    h.vm_mc_vm_mx_l1_tlb_cntl          = 0x161Bu;

    h.vm_invalidate_eng0_sem           = 0x1635u;
    h.vm_invalidate_eng0_req           = 0x1647u;
    h.vm_invalidate_eng0_ack           = 0x1659u;
    h.vm_invalidate_eng0_addr_range_lo = 0x166Bu;
    h.vm_invalidate_eng0_addr_range_hi = 0x166Cu;

    h.ctx_distance      = 1u;
    h.ctx_addr_distance = 2u;
    h.eng_distance      = 1u;
    h.eng_addr_distance = 2u;
    h.inited            = true;
    return kIOReturnSuccess;
}

// ---- Production-extracted resource allocation & PDB0 geometry ----

kern_return_t
gmc_alloc_resources(const DeviceContext &dev, GMCContext &gmc)
{
    if (!gmc.inited) return kIOReturnNotReady;
    if (gmc.gart_pt_bus != 0ull) return kIOReturnSuccess;

    const uint64_t gartPtOff  = dev.vramBase + kGMCGartPTVRAMOffset;
    const uint64_t scratchOff = dev.vramBase + kGMCScratchVRAMOffset;
    const uint64_t pdb0Off    = dev.vramBase + kGMCPDB0VRAMOffset;
    const uint64_t requiredEnd = pdb0Off + kGMCPDB0Bytes;
    if (dev.vramLimit == 0ull || requiredEnd > dev.vramLimit) {
        GMC_LOG("alloc_resources: vramLimit=%#llx too small for PT/scratch/PDB0 end=%#llx",
                (unsigned long long)dev.vramLimit, (unsigned long long)requiredEnd);
        return kIOReturnNoMemory;
    }

    SysMem dummy {};
    const kern_return_t kr = sysmem_alloc(dummy, kAMDGPUGPUPageSize, kAMDGPUGPUPageSize);
    if (kr != kIOReturnSuccess || dummy.bus == 0ull) {
        sysmem_free(dummy);
        return (kr != kIOReturnSuccess) ? kr : kIOReturnNoMemory;
    }

    bar0_memset_vram(dev, gartPtOff, 0u, kGMCGartPTBytes);
    bar0_memset_vram(dev, scratchOff, 0u, kGMCScratchBytes);
    bar0_memset_vram(dev, pdb0Off, 0u, kGMCPDB0Bytes);

    gmc.dummy_page              = dummy;
    gmc.dummy_page_bus          = dummy.bus;
    gmc.gart_pt_vram_offset     = gartPtOff;
    gmc.gart_pt_bus             = dev.vramMC(gartPtOff);
    gmc.gart_pt_size            = kGMCGartPTBytes;
    gmc.mem_scratch_vram_offset = scratchOff;
    gmc.mem_scratch_bus         = dev.vramMC(scratchOff);
    gmc.pdb0_vram_offset        = pdb0Off;
    gmc.pdb0_bus                = dev.vramMC(pdb0Off);
    gmc.gart_bump_start         = kAMDGPUGPUPageSize; // reserve page 0
    gmc.gart_bump_offset        = kAMDGPUGPUPageSize;
    return kIOReturnSuccess;
}

void
gmc_release_resources(GMCContext &gmc)
{
    vram_slab_destroy(gmc);
    sysmem_free(gmc.dummy_page);
    gmc.dummy_page_bus          = 0ull;
    gmc.gart_pt_vram_offset     = 0ull;
    gmc.gart_pt_bus             = 0ull;
    gmc.gart_pt_size            = 0ull;
    gmc.mmhub.gart_enabled      = false;
    gmc.gfxhub.gart_enabled     = false;
    gmc.mem_scratch_vram_offset = 0ull;
    gmc.mem_scratch_bus         = 0ull;
    gmc.pdb0_vram_offset        = 0ull;
    gmc.pdb0_bus                = 0ull;
    gmc.gart_bump_start         = 0ull;
    gmc.gart_bump_offset        = 0ull;
}

static kern_return_t
gmc_pdb0_compute_geometry(uint32_t block_size, uint64_t vram_start, uint64_t real_vram_size,
                          uint64_t gart_start, uint64_t gart_size, uint32_t pdb0_entries,
                          PDB0Geometry &out)
{
    out = PDB0Geometry {};
    if (block_size != 12u || real_vram_size == 0ull || gart_size == 0ull || pdb0_entries == 0u) {
        return kIOReturnUnsupported;
    }

    const uint64_t pde_span = 1ULL << (21u + block_size); // 8 GiB at block_size == 12
    if (vram_start != 0x8000000000ULL || gart_size > pde_span) {
        return kIOReturnUnsupported;
    }
    if ((vram_start % pde_span) != 0ull || (gart_start % pde_span) != 0ull ||
        gart_start < vram_start) {
        return kIOReturnUnsupported;
    }

    const uint64_t idx_ident = vram_start / pde_span;
    const uint64_t n_leaves  = (real_vram_size + pde_span - 1ull) / pde_span;
    const uint64_t idx_gart  = gart_start / pde_span;

    if (idx_gart >= pdb0_entries || idx_ident + n_leaves > pdb0_entries) {
        return kIOReturnNoSpace;
    }
    if (idx_gart < idx_ident + n_leaves) {
        return kIOReturnUnsupported;
    }

    out.pde_span  = pde_span;
    out.idx_ident = static_cast<uint32_t>(idx_ident);
    out.idx_gart  = static_cast<uint32_t>(idx_gart);
    out.n_leaves  = static_cast<uint32_t>(n_leaves);
    return kIOReturnSuccess;
}

static void
hub_init_system_aperture_regs(const DeviceContext &dev, const GMCContext &gmc,
                              const HubContext &hub, bool use_high_base)
{
    // Disable AGP aperture (base=0, bot=agp_start>>24, top=agp_end>>24) unless skipped.
    if (!use_high_base &&
        hub.vm_mc_vm_agp_base != 0u &&
        hub.vm_mc_vm_agp_bot != 0u &&
        hub.vm_mc_vm_agp_top != 0u) {
        WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_mc_vm_agp_base), 0u);
        WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_mc_vm_agp_bot),
               static_cast<uint32_t>(gmc.agp_start >> 24));
        WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_mc_vm_agp_top),
               static_cast<uint32_t>(gmc.agp_end >> 24));
    }

    if (hub.vm_system_aperture_low_addr != 0u && hub.vm_system_aperture_high_addr != 0u) {
        const uint64_t low  = (gmc.agp_end > 0ull && gmc.agp_start < gmc.vram_start)
            ? gmc.agp_start : gmc.vram_start;
        const uint64_t high = (gmc.agp_end > gmc.vram_end) ? gmc.agp_end : gmc.vram_end;
        WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_system_aperture_low_addr),
               static_cast<uint32_t>(low >> 18));
        WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_system_aperture_high_addr),
               static_cast<uint32_t>(high >> 18));
    }

    if (hub.vm_system_aperture_default_addr_lo != 0u &&
        hub.vm_system_aperture_default_addr_hi != 0u &&
        gmc.mem_scratch_bus != 0ull) {
        const uint64_t scratchPa =
            (gmc.mem_scratch_bus - gmc.vram_start) + gmc.vram_base_offset;
        const uint64_t defPfn = scratchPa >> 12;
        WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_system_aperture_default_addr_lo),
               static_cast<uint32_t>(defPfn & 0xFFFFFFFFULL));
        WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_system_aperture_default_addr_hi),
               static_cast<uint32_t>(defPfn >> 32));
    }

    if (hub.vm_l2_protection_fault_default_addr_lo != 0u &&
        hub.vm_l2_protection_fault_default_addr_hi != 0u &&
        gmc.dummy_page_bus != 0ull) {
        const uint64_t dummyPfn = gmc.dummy_page_bus >> 12;
        WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_l2_protection_fault_default_addr_lo),
               static_cast<uint32_t>(dummyPfn & 0xFFFFFFFFULL));
        WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_l2_protection_fault_default_addr_hi),
               static_cast<uint32_t>(dummyPfn >> 32));
    }

    if (hub.vm_l2_protection_fault_cntl2 != 0u) {
        const uint32_t pfc2Reg =
            SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_l2_protection_fault_cntl2);
        uint32_t pfc2 = RREG32(dev, pfc2Reg);
        pfc2 = REG_SET_FIELD(pfc2, MMVM_L2_PROTECTION_FAULT_CNTL2,
                             ACTIVE_PAGE_MIGRATION_PTE_READ_RETRY, 1);
        WREG32(dev, pfc2Reg, pfc2);
    }
}

// ---- Hub GART / L2 / VMID hardware programming ----

static void
hub_init_gart_aperture_regs(const DeviceContext &dev, const GMCContext &gmc, const HubContext &h)
{
    // Hardware PT walker requires bit 0 (VALID) set on CONTEXT0_PAGE_TABLE_BASE_ADDR.
    const uint64_t ptWalker =
        gmc_vram_walker_pa(gmc.gart_pt_bus, gmc.vram_start, gmc.vram_base_offset) | PTEFlags::VALID;
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx0_pt_base_lo),
           static_cast<uint32_t>(ptWalker & 0xFFFFFFFFULL));
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx0_pt_base_hi),
           static_cast<uint32_t>(ptWalker >> 32));
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx0_pt_start_lo),
           static_cast<uint32_t>((gmc.gart_start >> 12) & 0xFFFFFFFFULL));
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx0_pt_start_hi),
           static_cast<uint32_t>(gmc.gart_start >> 44));
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx0_pt_end_lo),
           static_cast<uint32_t>((gmc.gart_end >> 12) & 0xFFFFFFFFULL));
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx0_pt_end_hi),
           static_cast<uint32_t>(gmc.gart_end >> 44));
}

static void
hub_init_tlb_regs(const DeviceContext &dev, const HubContext &h)
{
    const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_mc_vm_mx_l1_tlb_cntl);
    uint32_t tmp = RREG32(dev, reg);
    tmp = REG_SET_FIELD(tmp, MMMC_VM_MX_L1_TLB_CNTL, ENABLE_L1_TLB, 1);
    tmp = REG_SET_FIELD(tmp, MMMC_VM_MX_L1_TLB_CNTL, SYSTEM_ACCESS_MODE, 3);
    tmp = REG_SET_FIELD(tmp, MMMC_VM_MX_L1_TLB_CNTL, ENABLE_ADVANCED_DRIVER_MODEL, 1);
    tmp = REG_SET_FIELD(tmp, MMMC_VM_MX_L1_TLB_CNTL, SYSTEM_APERTURE_UNMAPPED_ACCESS, 0);
    tmp = REG_SET_FIELD(tmp, MMMC_VM_MX_L1_TLB_CNTL, MTYPE, 3);
    WREG32(dev, reg, tmp);
}

static void
hub_init_cache_regs(const DeviceContext &dev, const HubContext &h)
{
    uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_cntl);
    uint32_t tmp = RREG32(dev, reg);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, ENABLE_L2_CACHE, 1);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, ENABLE_L2_FRAGMENT_PROCESSING, 0);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, ENABLE_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY, 1);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, L2_PDE0_CACHE_TAG_GENERATION_MODE, 0);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, PDE_FAULT_CLASSIFICATION, 0);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, CONTEXT1_IDENTITY_ACCESS_MODE, 1);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL, IDENTITY_MODE_FRAGMENT_SIZE, 0);
    WREG32(dev, reg, tmp);

    reg = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_cntl2);
    tmp = RREG32(dev, reg);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL2, INVALIDATE_ALL_L1_TLBS, 1);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL2, INVALIDATE_L2_CACHE, 1);
    WREG32(dev, reg, tmp);

    const uint32_t cntl3Def = (h.ip == IPBlock::GC) ? 0x80120007u : 0x80100007u;
    reg = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_cntl3);
    tmp = cntl3Def;
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL3, BANK_SELECT, 9);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL3, L2_CACHE_BIGK_FRAGMENT_SIZE, 6);
    WREG32(dev, reg, tmp);

    reg = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_cntl4);
    tmp = 0x000000C1u;
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL4, VMC_TAP_PDE_REQUEST_PHYSICAL, 0);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL4, VMC_TAP_PTE_REQUEST_PHYSICAL, 0);
    WREG32(dev, reg, tmp);

    reg = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_cntl5);
    tmp = 0x00003FE0u;
    tmp = REG_SET_FIELD(tmp, MMVM_L2_CNTL5, L2_CACHE_SMALLK_FRAGMENT_SIZE, 0);
    WREG32(dev, reg, tmp);
}

static void
hub_enable_system_domain(const DeviceContext &dev, const HubContext &h)
{
    const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx0_cntl);
    uint32_t tmp = RREG32(dev, reg);
    tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT0_CNTL, ENABLE_CONTEXT, 1);
    tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT0_CNTL, PAGE_TABLE_DEPTH, 0);
    tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT0_CNTL, RETRY_PERMISSION_OR_INVALID_PAGE_FAULT, 0);
    WREG32(dev, reg, tmp);
}

static void
hub_disable_identity_aperture(const DeviceContext &dev, const HubContext &h)
{
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_context1_identity_aperture_low_lo),  0xFFFFFFFFu);
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_context1_identity_aperture_low_hi),  0x0000000Fu);
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_context1_identity_aperture_high_lo), 0u);
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_context1_identity_aperture_high_hi), 0u);
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_context_identity_physical_offset_lo), 0u);
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_l2_context_identity_physical_offset_hi), 0u);
}

static void
hub_setup_vmid_config(const DeviceContext &dev, const GMCContext &gmc, const HubContext &h)
{
    const uint32_t cntlBase = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx1_cntl);
    const uint32_t stLoBase = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx1_pt_start_lo);
    const uint32_t stHiBase = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx1_pt_start_hi);
    const uint32_t enLoBase = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx1_pt_end_lo);
    const uint32_t enHiBase = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.ctx1_pt_end_hi);
    const uint64_t endPfn   = (gmc.max_pfn > 0ull) ? (gmc.max_pfn - 1ull) : 0ull;

    for (uint32_t i = 0u; i <= 14u; ++i) {
        const uint32_t cntlReg = cntlBase + i * h.ctx_distance;
        uint32_t tmp = RREG32(dev, cntlReg);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, ENABLE_CONTEXT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, PAGE_TABLE_DEPTH, gmc.num_level);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, RANGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, PDE0_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, VALID_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, READ_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, WRITE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, PAGE_TABLE_BLOCK_SIZE, gmc.block_size - 9u);
        // MMHUB VMID 15 is dedicated to DCN HUBP: fail closed (non-retry) so a display
        // translation fault never stalls HUBP indefinitely.
        const uint32_t retryFault = (h.ip == IPBlock::MMHUB && i == 14u) ? 0u : 1u;
        tmp = REG_SET_FIELD(tmp, MMVM_CONTEXT1_CNTL, RETRY_PERMISSION_OR_INVALID_PAGE_FAULT, retryFault);
        WREG32(dev, cntlReg, tmp);

        WREG32(dev, stLoBase + i * h.ctx_addr_distance, 0u);
        WREG32(dev, stHiBase + i * h.ctx_addr_distance, 0u);
        WREG32(dev, enLoBase + i * h.ctx_addr_distance, static_cast<uint32_t>(endPfn & 0xFFFFFFFFULL));
        WREG32(dev, enHiBase + i * h.ctx_addr_distance, static_cast<uint32_t>(endPfn >> 32));
    }
}

static void
hub_program_invalidation(const DeviceContext &dev, const HubContext &h)
{
    const uint32_t loBase = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_invalidate_eng0_addr_range_lo);
    const uint32_t hiBase = SOC15_REG_OFFSET_BIDX(dev, h.ip, h.base_idx, h.vm_invalidate_eng0_addr_range_hi);
    for (uint32_t i = 0u; i < 18u; ++i) {
        WREG32(dev, loBase + i * h.eng_addr_distance, 0xFFFFFFFFu);
        WREG32(dev, hiBase + i * h.eng_addr_distance, 0x1Fu);
    }
}

kern_return_t
gmc_mmhub_gart_enable(DeviceContext &dev, GMCContext &gmc)
{
    if (!gmc.mmhub.inited || gmc.gart_pt_bus == 0ull || !dev.ip.isResolved(gmc.mmhub.ip)) {
        return kIOReturnNotReady;
    }

    PDB0Geometry geom {};
    (void)gmc_pdb0_compute_geometry(12u, gmc.vram_start, gmc.real_vram_size,
                                    gmc.gart_start, gmc.gart_size, kGMCPDB0Entries, geom);

    hub_init_gart_aperture_regs(dev, gmc, gmc.mmhub);
    hub_init_system_aperture_regs(dev, gmc, gmc.mmhub, false);
    hub_init_tlb_regs(dev, gmc.mmhub);
    hub_init_cache_regs(dev, gmc.mmhub);
    hub_enable_system_domain(dev, gmc.mmhub);
    hub_disable_identity_aperture(dev, gmc.mmhub);
    hub_setup_vmid_config(dev, gmc, gmc.mmhub);
    hub_program_invalidation(dev, gmc.mmhub);
    gmc.mmhub.gart_enabled = true;
    return kIOReturnSuccess;
}

kern_return_t
gmc_gfxhub_gart_enable(DeviceContext &dev, GMCContext &gmc)
{
    if (!gmc.gfxhub.inited || gmc.gart_pt_bus == 0ull || !dev.ip.isResolved(gmc.gfxhub.ip)) {
        return kIOReturnNotReady;
    }
    ScopedGfxOffGuard gfxGuard(dev, true);
    if (!gfxGuard.ok()) return gfxGuard.status();

    hub_init_gart_aperture_regs(dev, gmc, gmc.gfxhub);
    hub_init_system_aperture_regs(dev, gmc, gmc.gfxhub, false);
    hub_init_tlb_regs(dev, gmc.gfxhub);
    hub_init_cache_regs(dev, gmc.gfxhub);
    hub_enable_system_domain(dev, gmc.gfxhub);
    hub_disable_identity_aperture(dev, gmc.gfxhub);
    hub_setup_vmid_config(dev, gmc, gmc.gfxhub);
    hub_program_invalidation(dev, gmc.gfxhub);
    gmc.gfxhub.gart_enabled = true;
    return kIOReturnSuccess;
}

kern_return_t
gmc_set_fault_enable_default(DeviceContext &dev, const HubContext &hub, bool value)
{
    if (!hub.inited || !dev.ip.isResolved(hub.ip)) return kIOReturnNotReady;
    ScopedGfxOffGuard gfxGuard(dev, hub.ip == IPBlock::GC);
    if (!gfxGuard.ok()) return gfxGuard.status();
    const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_l2_protection_fault_cntl);
    uint32_t tmp = RREG32(dev, reg);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, RANGE_PROTECTION_FAULT_ENABLE_DEFAULT, value);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, PDE0_PROTECTION_FAULT_ENABLE_DEFAULT, value);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, PDE1_PROTECTION_FAULT_ENABLE_DEFAULT, value);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, PDE2_PROTECTION_FAULT_ENABLE_DEFAULT, value);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, TRANSLATE_FURTHER_PROTECTION_FAULT_ENABLE_DEFAULT, value);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, NACK_PROTECTION_FAULT_ENABLE_DEFAULT, value);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, DUMMY_PAGE_PROTECTION_FAULT_ENABLE_DEFAULT, value);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, VALID_PROTECTION_FAULT_ENABLE_DEFAULT, value);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, READ_PROTECTION_FAULT_ENABLE_DEFAULT, value);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, WRITE_PROTECTION_FAULT_ENABLE_DEFAULT, value);
    tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, EXECUTE_PROTECTION_FAULT_ENABLE_DEFAULT, value);
    if (!value) {
        tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, CRASH_ON_NO_RETRY_FAULT, 1);
        tmp = REG_SET_FIELD(tmp, MMVM_L2_PROTECTION_FAULT_CNTL, CRASH_ON_RETRY_FAULT, 1);
    }
    WREG32(dev, reg, tmp);
    return kIOReturnSuccess;
}

kern_return_t
gmc_init(DeviceContext &dev, GMCContext &gmc)
{
    kern_return_t r = gmc_mc_init(dev, gmc);
    if (r != kIOReturnSuccess) return r;
    r = gmc_vram_alloc_init(dev, gmc);
    if (r != kIOReturnSuccess) return r;
    r = gmc_mmhub_offsets_init(gmc);
    if (r != kIOReturnSuccess) return r;
    r = gmc_gfxhub_offsets_init(gmc);
    if (r != kIOReturnSuccess) return r;
    r = gmc_alloc_resources(dev, gmc);
    if (r != kIOReturnSuccess) return r;

    if (dev.ip.isResolved(gmc.mmhub.ip)) {
        r = gmc_mmhub_gart_enable(dev, gmc);
        if (r != kIOReturnSuccess) return r;
    }
    if (dev.ip.isResolved(IPBlock::HDP)) {
        (void)gmc_hdp_flush(dev);
    }
    if (dev.ip.isResolved(gmc.mmhub.ip)) {
        (void)gmc_set_fault_enable_default(dev, gmc.mmhub, true);
        r = gmc_flush_gpu_tlb(dev, gmc, gmc.mmhub, 0u, 0u);
        if (r != kIOReturnSuccess) return r;
    }

    dev.gmcReady = true;
    GMC_LOG("GMCInit complete");
    return kIOReturnSuccess;
}

static IOLock *ensure_mmhub_invalidate_lock() {
    IOLock *lk = __atomic_load_n(&gMmhubInvalidateLock, __ATOMIC_ACQUIRE);
    if (lk != nullptr) return lk;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&gMmhubInvalidateLock, &expected, fresh,
                                    false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}

static kern_return_t flush_mmhub(DeviceContext &dev, uint32_t sem_reg,
                                 uint32_t req_reg, uint32_t req,
                                 uint32_t ack_reg, uint32_t vmidMask) {
    if (pcie_link_lost(dev)) return kIOReturnNotAttached;
    IOLock *const lock = ensure_mmhub_invalidate_lock();
    if (!lock) return kIOReturnNoResources;
    IOLockLock(lock);
    uint32_t value = 0u;
    const bool acquired = poll_reg(dev, sem_reg, 1u, 1u, 100000u, &value) && value != 0xFFFFFFFFu;
    bool acked = false;
    if (acquired) {
        WREG32(dev, req_reg, req);
        acked = poll_reg(dev, ack_reg, vmidMask, vmidMask, 100000u, &value) && value != 0xFFFFFFFFu;
        WREG32(dev, sem_reg, 0u);
    }
    IOLockUnlock(lock);
    if (value == 0xFFFFFFFFu) {
        (void)pcie_check_mmio_val(dev, acquired ? ack_reg : sem_reg, value);
        return kIOReturnNotAttached;
    }
    if (pcie_link_lost(dev)) return kIOReturnNotAttached;
    if (!acked) {
        GMC_LOG("MMHUB TLB flush timed out waiting for %s (request=%#x, value=%#x)",
                acquired ? "ACK" : "semaphore", (unsigned)req, (unsigned)value);
        return kIOReturnTimeout;
    }
    return kIOReturnSuccess;
}

// ---- TLB invalidation (engine 17, Switch 83 bounded spin-poll + fallback) ----

kern_return_t
gmc_flush_gpu_tlb_mask_awake(DeviceContext &dev, const GMCContext &gmc,
                             const HubContext &hub, uint16_t vmid_mask, uint32_t flush_type)
{
    const uint64_t call_start_us = tlb83_now_us(nullptr);
    (void)gmc;
    if (!hub.inited || !dev.ip.isResolved(hub.ip)) return kIOReturnNotReady;
    if (vmid_mask == 0u || flush_type > 7u) return kIOReturnBadArgument;
    if (pcie_link_lost(dev)) return kIOReturnNotAttached;

    // Caller holds an outer ScopedGfxOffGuard before gTlbLock when hub is GC.
    if (hub.ip == IPBlock::GC && !dev.gfxoffAwakeForMmio()) {
        return kIOReturnNotReady;
    }

    const uint32_t expected = static_cast<uint32_t>(vmid_mask);
    uint32_t req = 0u;
    req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG0_REQ, PER_VMID_INVALIDATE_REQ, expected);
    req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG0_REQ, FLUSH_TYPE, flush_type & 0x7u);
    req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PTES, 1);
    req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE0, 1);
    req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE1, 1);
    req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG0_REQ, INVALIDATE_L2_PDE2, 1);
    req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG0_REQ, INVALIDATE_L1_PTES, 1);
    req = REG_SET_FIELD(req, MMVM_INVALIDATE_ENG0_REQ, CLEAR_PROTECTION_FAULT_STATUS_ADDR, 0);

    constexpr unsigned kFlushEng = kGartInvalidateEngine;
    const uint32_t req_reg =
        SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_invalidate_eng0_req) +
        kFlushEng * hub.eng_distance;
    const uint32_t ack_reg =
        SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_invalidate_eng0_ack) +
        kFlushEng * hub.eng_distance;

    if (hub.ip == IPBlock::MMHUB) {
        const uint32_t sem_reg =
            SOC15_REG_OFFSET_BIDX(dev, hub.ip, hub.base_idx, hub.vm_invalidate_eng0_sem) +
            kFlushEng * hub.eng_distance;
        return flush_mmhub(dev, sem_reg, req_reg, req, ack_reg, expected);
    }

    uint32_t value = 0u;
    bool acked = false;
    if (__atomic_load_n(&gTlb83On, __ATOMIC_ACQUIRE) == RDNA4_TLB83_ON) {
        acked = tlb83_request_and_wait(dev, req_reg, req, ack_reg, expected, &value);
    } else {
        const uint64_t t0 = tlb83_now_us(nullptr);
        WREG32(dev, req_reg, req);
        acked = poll_reg(dev, ack_reg, expected, expected,
                         /*timeout_us*/ 100000, &value);
        tlb83_note_off(t0, acked);
    }
    const uint64_t call_end_us = tlb83_now_us(nullptr);
    const uint64_t elapsed_us = call_end_us >= call_start_us ? call_end_us - call_start_us : 0ull;

    if (value == 0xFFFFFFFFu) {
        (void)pcie_check_mmio_val(dev, ack_reg, value);
        return kIOReturnNotAttached;
    }
    if (pcie_link_lost(dev)) {
        return kIOReturnNotAttached;
    }

    if (!acked) {
        GMC_LOG("flush_gpu_tlb: ack timeout (req=%#x ack=%#x ip=%u eng=%u) vmid_mask=%#x type=%u call_start_us=%llu elapsed_us=%llu (includes leaf-lock wait)",
                (unsigned)req, (unsigned)value, (unsigned)hub.ip,
                (unsigned)kFlushEng, (unsigned)vmid_mask, (unsigned)flush_type,
                (unsigned long long)call_start_us, (unsigned long long)elapsed_us);
        return kIOReturnTimeout;
    }

    if (rdna4_tlb83_ack_line(&gTlb83S))
        GMC_LOG("flush_gpu_tlb(ip=%u vmid_mask=%#x type=%u): req=%#x acked call_start_us=%llu elapsed_us=%llu (includes leaf-lock wait)",
                (unsigned)hub.ip, (unsigned)vmid_mask, (unsigned)flush_type,
                (unsigned)req, (unsigned long long)call_start_us, (unsigned long long)elapsed_us);
    dma_telemetry_note_tlb_flush();
    return kIOReturnSuccess;
}

kern_return_t
gmc_flush_gpu_tlb_mask(DeviceContext &dev, const GMCContext &gmc,
                       const HubContext &hub, uint16_t vmid_mask, uint32_t flush_type)
{
    if (!hub.inited || !dev.ip.isResolved(hub.ip)) return kIOReturnNotReady;
    if (vmid_mask == 0u || flush_type > 7u) return kIOReturnBadArgument;
    if (pcie_link_lost(dev)) return kIOReturnNotAttached;

    ScopedGfxOffGuard gfxGuard(dev, hub.ip == IPBlock::GC);
    if (!gfxGuard.ok()) return gfxGuard.status();
    return gmc_flush_gpu_tlb_mask_awake(dev, gmc, hub, vmid_mask, flush_type);
}

kern_return_t
gmc_flush_gpu_tlb_awake(DeviceContext &dev, const GMCContext &gmc,
                        const HubContext &hub, uint32_t vmid, uint32_t flush_type)
{
    if (!hub.inited || !dev.ip.isResolved(hub.ip)) return kIOReturnNotReady;
    if (vmid >= 16u || flush_type > 7u) return kIOReturnBadArgument;
    return gmc_flush_gpu_tlb_mask_awake(dev, gmc, hub, static_cast<uint16_t>(1u << vmid), flush_type);
}

kern_return_t
gmc_flush_gpu_tlb(DeviceContext &dev, const GMCContext &gmc,
                  const HubContext &hub, uint32_t vmid, uint32_t flush_type)
{
    if (!hub.inited || !dev.ip.isResolved(hub.ip)) return kIOReturnNotReady;
    if (vmid >= 16u || flush_type > 7u) return kIOReturnBadArgument;
    return gmc_flush_gpu_tlb_mask(dev, gmc, hub, static_cast<uint16_t>(1u << vmid), flush_type);
}

} // namespace amdgpu
