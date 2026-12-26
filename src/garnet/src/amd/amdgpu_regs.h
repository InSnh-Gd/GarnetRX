// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Portions ported from lemonade-sdk/mac-amdgpu (dext/amdgpu/amdgpu_regs.h,
// commit 99f17badeb85d1596ed0487993d09d05fa812fa5):
//   Copyright (c) 2026 Geramy Loveless (MIT License)
// Adapted to x86_64 macOS IOKit kernel BAR5/BAR0/BAR2 mappings with
// lock-serialized MM_INDEX VRAM access and cached HDP flush remapping.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>

#include "amdgpu_ip.h"
#include "amdgpu_asic.h"
#ifdef KERNEL
#include "amdgpu_log.h"
#endif
#include "garnet_pcie_linkloss_pure.h"
#include "ipdiscovery.hpp"

#define REG_SET_FIELD(value, reg, field, val) \
    ((((value) & ~(reg##__##field##_MASK))) | \
     ((((uint32_t)(val)) << (reg##__##field##__SHIFT)) & \
      (reg##__##field##_MASK)))

#define REG_GET_FIELD(value, reg, field) \
    (((value) & (reg##__##field##_MASK)) >> (reg##__##field##__SHIFT))

namespace amdgpu {

struct DeviceContext {
    volatile uint32_t   *rmmio         { nullptr };
    size_t               rmmioSize     { 0 };
    volatile uint8_t    *bar0          { nullptr };
    size_t               bar0Size      { 0 };
    uint64_t             bar0Phys      { 0 };
    volatile uint8_t    *bar2          { nullptr };
    size_t               bar2Size      { 0 };
    uint64_t             bar2Phys      { 0 };

    uint64_t             vramSizeBytes { 0 };
    uint64_t             vramBase      { 0 };
    // rdna4rebar::plan_bar0's vramLimit (caps CPU-visible BAR0 window below FW reserve).
    uint64_t             vramLimit     { 0 };
    uint64_t             vramMcBase    { 0 };

    uint16_t             pciDeviceId   { 0 };
    uint8_t              pciRevId      { 0 };

    IPBaseTable          ip            {};
    GcGeometry           gc            {};
    IpDiscovery::VcnInfo vcnDiscovery  {};

    bool                 psoCAlive     { false };
    bool                 smuOnline     { false };
    mutable bool         smuMessagePending { false };
    mutable bool         smuUclkUnpinned   { false };
    uint32_t             smuDriverIfVersion { 0 };
    mutable uint32_t     smuMetricsIfVersion { 0 };
    mutable uint64_t     smuDriverDramAddrMc { 0 };
    bool                 gmcReady      { false };
    bool                 doorbell_works { false };
    bool                 gfxoffPowerQuarantined { false };
    mutable bool         gfxoffHwAllowed { false };
    mutable bool         gfxoffFaulted   { false };
    mutable bool         gfxoffGuardNeeded { true };
    mutable uint64_t     gfxoffFastState   { 0ull };

    DoorbellState        doorbell      {};

    // Lock ordering: gVramMmLock -> mmIndexLock (leaf lock around MM_INDEX/MM_INDEX_HI/MM_DATA).
    IOLock              *mmIndexLock   { nullptr };

    // Cached BAR5 dword offset of REMAP_HDP_MEM_FLUSH_CNTL (0 = uncached; invalidated on NBIF remap).
    mutable uint32_t     hdpFlushRemapOff { 0u };

    // Optional PCI config 32-bit read callback (offset 0x00 = Vendor/Device ID) and
    // per-device atomic PCIe link-loss latch for fail-closed MMIO polling.
    using PciConfigRead32Fn = uint32_t (*)(void *opaque, uint8_t offset);
    PciConfigRead32Fn          pciConfigRead32 { nullptr };
    void                      *pciConfigCtx    { nullptr };
    uint32_t                   linkConfirmReg  { BootstrapRegs::RCC_CONFIG_MEMSIZE };
    garnet_pcie::LinkLossState linkLoss        {};

    uint64_t vramMC(uint64_t vramOffset) const { return vramMcBase + vramOffset; }

    bool graphicsPowerQuarantined() const {
        return __atomic_load_n(&gfxoffPowerQuarantined, __ATOMIC_ACQUIRE);
    }

    // Lock-free check that GC is awake and safe for MMIO when caller holds an outer ScopedGfxOffGuard.
    bool gfxoffAwakeForMmio() const {
        return !graphicsPowerQuarantined() &&
               !__atomic_load_n(&gfxoffFaulted, __ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&gfxoffHwAllowed, __ATOMIC_ACQUIRE);
    }

    // Teardown-only awake check after WillSleep/Shutdown sets gfxoffPowerQuarantined and
    // gfx_off_teardown() confirms DisallowGfxOff succeeded while MP1 is still live.
    bool gfxoffHwAwakeForTeardown() const {
        return !__atomic_load_n(&gfxoffFaulted, __ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&gfxoffHwAllowed, __ATOMIC_ACQUIRE);
    }
};

static inline void storeFence() {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("sfence" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline uint32_t SOC15_REG_OFFSET(const DeviceContext &ctx, IPBlock block, uint32_t reg) {
    return ctx.ip.get(block) + reg;
}

static inline uint32_t SOC15_REG_OFFSET_BIDX(const DeviceContext &ctx, IPBlock block,
                                             int baseIdx, uint32_t reg) {
    return ctx.ip.getBase(block, baseIdx) + reg;
}

// ---- Lightweight PCIe 0xFFFFFFFF link-loss fail-closed guard ----

static inline bool pcie_link_lost(const DeviceContext &ctx) {
    return ctx.linkLoss.is_lost();
}

static inline void pcie_link_reset(const DeviceContext &ctx) {
    ctx.linkLoss.reset();
}

static inline uint32_t pcie_confirm_reg_of(const DeviceContext &ctx) {
    return (ctx.linkConfirmReg != 0u) ? ctx.linkConfirmReg : BootstrapRegs::RCC_CONFIG_MEMSIZE;
}

static inline garnet_pcie::RegProbeResult pcie_read_confirm_raw(const DeviceContext &ctx) {
    const uint32_t reg = pcie_confirm_reg_of(ctx);
    if (!ctx.rmmio) return { false, garnet_pcie::kMmioAllOnes };
    const uint64_t byteOff = static_cast<uint64_t>(reg) * 4ull;
    if (byteOff + 4ull > static_cast<uint64_t>(ctx.rmmioSize)) {
        return { false, garnet_pcie::kMmioAllOnes };
    }
    return { true, ctx.rmmio[reg] };
}

static inline garnet_pcie::PciProbeResult pcie_read_pci_viddid(const DeviceContext &ctx) {
    if (!ctx.pciConfigRead32) return { false, 0u };
    return { true, ctx.pciConfigRead32(ctx.pciConfigCtx, 0x00u) };
}

static inline bool pcie_check_mmio_val(const DeviceContext &ctx, uint32_t polledReg,
                                       uint32_t observedVal) {
    const bool wasLost = pcie_link_lost(ctx);
    const bool lost = garnet_pcie::confirm_link_lost(
        ctx.linkLoss, polledReg, observedVal, ctx.pciDeviceId,
        [&]() { return pcie_read_confirm_raw(ctx); },
        [&]() { return pcie_read_pci_viddid(ctx); });
#ifdef KERNEL
    if (__builtin_expect(!wasLost && lost, 0)) {
        AMDGPU_LOG("pcie", "link-loss LATCHED reg=%#x observed=%#x confirm(%#x)=%#x pciVidDid=%#x",
                   polledReg, observedVal, pcie_confirm_reg_of(ctx),
                   __atomic_load_n(&ctx.linkLoss.lastConfirmVal, __ATOMIC_RELAXED),
                   __atomic_load_n(&ctx.linkLoss.lastPciVidDid, __ATOMIC_RELAXED));
    }
#else
    (void)wasLost;
#endif
    return lost;
}

// Live link verification for clean init / S3 resume re-probe.
static inline bool pcie_link_probe_alive(const DeviceContext &ctx) {
    return garnet_pcie::probe_link_alive(
        ctx.linkLoss, pcie_confirm_reg_of(ctx), ctx.pciDeviceId,
        [&]() { return pcie_read_confirm_raw(ctx); },
        [&]() { return pcie_read_pci_viddid(ctx); });
}

// Slow-path probe for stalled SysMem fence waits (not called on fast sub-ms spins).
static inline bool pcie_poll_link_lost(const DeviceContext &ctx) {
    if (__builtin_expect(pcie_link_lost(ctx), 0)) return true;
    const uint32_t confirmReg = pcie_confirm_reg_of(ctx);
    const auto reg = pcie_read_confirm_raw(ctx);
    if (reg.readable) {
        return pcie_check_mmio_val(ctx, confirmReg, reg.val);
    }
    const auto pci = pcie_read_pci_viddid(ctx);
    if (pci.available && !garnet_pcie::pci_viddid_valid(pci.vidDid, ctx.pciDeviceId)) {
        ctx.linkLoss.latch(confirmReg, garnet_pcie::kMmioAllOnes, pci.vidDid);
#ifdef KERNEL
        AMDGPU_LOG("pcie", "link-loss LATCHED (unmapped confirmReg=%#x) pciVidDid=%#x",
                   confirmReg, pci.vidDid);
#endif
        return true;
    }
    return false;
}

// ---- BAR5 MMIO (32-bit bounds-checked volatile access) ----

static inline uint32_t RREG32(const DeviceContext &ctx, uint32_t reg) {
    if (__builtin_expect(pcie_link_lost(ctx), 0)) return 0xFFFFFFFFu;
    if (!ctx.rmmio) return 0xFFFFFFFFu;
    const uint64_t byteOff = static_cast<uint64_t>(reg) * 4ull;
    if (byteOff + 4ull > static_cast<uint64_t>(ctx.rmmioSize)) return 0xFFFFFFFFu;
    return ctx.rmmio[reg];
}

static inline void WREG32(const DeviceContext &ctx, uint32_t reg, uint32_t value) {
    if (__builtin_expect(pcie_link_lost(ctx), 0)) return;
    if (!ctx.rmmio) return;
    const uint64_t byteOff = static_cast<uint64_t>(reg) * 4ull;
    if (byteOff + 4ull > static_cast<uint64_t>(ctx.rmmioSize)) return;
    ctx.rmmio[reg] = value;
}

static inline uint32_t RREG32_abs(const DeviceContext &ctx, uint32_t regDwordOffset) {
    return RREG32(ctx, regDwordOffset);
}

// ---- BAR0 VRAM aperture (bounds-checked WC access) ----

static inline uint64_t bar0_cpu_bound(const DeviceContext &ctx) {
    uint64_t bound = static_cast<uint64_t>(ctx.bar0Size);
    if (ctx.vramLimit != 0ull && ctx.vramLimit < bound) bound = ctx.vramLimit;
    if (ctx.vramSizeBytes != 0ull && ctx.vramSizeBytes < bound) bound = ctx.vramSizeBytes;
    return bound;
}

static inline bool bar0_range_ok(const DeviceContext &ctx, uint64_t byteOffset, uint64_t sizeBytes) {
    if (!ctx.bar0 || sizeBytes == 0ull) return false;
    const uint64_t bound = bar0_cpu_bound(ctx);
    return byteOffset <= bound && sizeBytes <= (bound - byteOffset);
}

static inline uint32_t RBAR0_32(const DeviceContext &ctx, uint64_t byteOffset) {
    const uint64_t bound = bar0_cpu_bound(ctx);
    if (!ctx.bar0 || byteOffset > bound || bound - byteOffset < 4ull) return 0xFFFFFFFFu;
    return *reinterpret_cast<const volatile uint32_t *>(ctx.bar0 + byteOffset);
}

static inline uint32_t RBAR2_32(const DeviceContext &ctx, uint64_t byteOffset) {
    return RBAR0_32(ctx, byteOffset);
}

static inline uint64_t RBAR0_64(const DeviceContext &ctx, uint64_t byteOffset) {
    const uint64_t bound = bar0_cpu_bound(ctx);
    if (!ctx.bar0 || byteOffset > bound || bound - byteOffset < 8ull) return 0xFFFFFFFFFFFFFFFFull;
    return *reinterpret_cast<const volatile uint64_t *>(ctx.bar0 + byteOffset);
}

static inline void WBAR0_32(const DeviceContext &ctx, uint64_t byteOffset, uint32_t value) {
    const uint64_t bound = bar0_cpu_bound(ctx);
    if (!ctx.bar0 || byteOffset > bound || bound - byteOffset < 4ull) return;
    *reinterpret_cast<volatile uint32_t *>(ctx.bar0 + byteOffset) = value;
    storeFence();
}

static inline void WBAR0_64(const DeviceContext &ctx, uint64_t byteOffset, uint64_t value) {
    const uint64_t bound = bar0_cpu_bound(ctx);
    if (!ctx.bar0 || byteOffset > bound || bound - byteOffset < 8ull) return;
    *reinterpret_cast<volatile uint64_t *>(ctx.bar0 + byteOffset) = value;
    storeFence();
}

// Unfenced write-combining store for bulk page-table updates; caller issues storeFence().
static inline void WBAR0_64_WC(const DeviceContext &ctx, uint64_t byteOffset, uint64_t value) {
    const uint64_t bound = bar0_cpu_bound(ctx);
    if (!ctx.bar0 || byteOffset > bound || bound - byteOffset < 8ull) return;
    *reinterpret_cast<volatile uint64_t *>(ctx.bar0 + byteOffset) = value;
}

static inline void bar0_memcpy_to_vram(const DeviceContext &ctx, uint64_t vramByteOffset,
                                       const void *src, uint64_t sizeBytes) {
    if (!ctx.bar0 || !src || sizeBytes == 0ull) return;
    const uint64_t bound = bar0_cpu_bound(ctx);
    if (vramByteOffset > bound || sizeBytes > bound - vramByteOffset) return;
    const uint8_t *bytes = static_cast<const uint8_t *>(src);
    uint64_t off = 0;

    while (((vramByteOffset + off) & 7ull) != 0ull && off + 4ull <= sizeBytes) {
        uint32_t v = 0;
        memcpy(&v, bytes + off, 4);
        *reinterpret_cast<volatile uint32_t *>(ctx.bar0 + vramByteOffset + off) = v;
        off += 4ull;
    }
    while (off + 8ull <= sizeBytes) {
        uint64_t v = 0;
        memcpy(&v, bytes + off, 8);
        *reinterpret_cast<volatile uint64_t *>(ctx.bar0 + vramByteOffset + off) = v;
        off += 8ull;
    }
    while (off + 4ull <= sizeBytes) {
        uint32_t v = 0;
        memcpy(&v, bytes + off, 4);
        *reinterpret_cast<volatile uint32_t *>(ctx.bar0 + vramByteOffset + off) = v;
        off += 4ull;
    }
    while (off < sizeBytes) {
        ctx.bar0[vramByteOffset + off] = bytes[off];
        ++off;
    }
    storeFence();
}

static inline void vram_memcpy(const DeviceContext &ctx, uint64_t vramByteOffset,
                               const void *src, uint64_t sizeBytes) {
    bar0_memcpy_to_vram(ctx, vramByteOffset, src, sizeBytes);
}

static inline bool bar0_memcpy_from_vram(const DeviceContext &ctx, uint64_t vramByteOffset,
                                         void *dst, uint64_t sizeBytes) {
    if (!ctx.bar0 || !dst || sizeBytes == 0ull) return false;
    const uint64_t bound = bar0_cpu_bound(ctx);
    if (vramByteOffset > bound || sizeBytes > bound - vramByteOffset) return false;
    uint8_t *bytes = static_cast<uint8_t *>(dst);
    uint64_t off = 0ull;

    while (((vramByteOffset + off) & 7ull) != 0ull && off + 4ull <= sizeBytes) {
        const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(ctx.bar0 + vramByteOffset + off);
        memcpy(bytes + off, &v, 4);
        off += 4ull;
    }
    while (off + 8ull <= sizeBytes) {
        const uint64_t v = *reinterpret_cast<const volatile uint64_t *>(ctx.bar0 + vramByteOffset + off);
        memcpy(bytes + off, &v, 8);
        off += 8ull;
    }
    while (off + 4ull <= sizeBytes) {
        const uint32_t v = *reinterpret_cast<const volatile uint32_t *>(ctx.bar0 + vramByteOffset + off);
        memcpy(bytes + off, &v, 4);
        off += 4ull;
    }
    while (off < sizeBytes) {
        bytes[off] = ctx.bar0[vramByteOffset + off];
        ++off;
    }
    return true;
}

static inline void bar0_memset_vram(const DeviceContext &ctx, uint64_t vramByteOffset,
                                    uint32_t pattern, uint64_t sizeBytes) {
    if (!ctx.bar0 || sizeBytes == 0ull) return;
    const uint64_t bound = bar0_cpu_bound(ctx);
    if (vramByteOffset > bound || sizeBytes > bound - vramByteOffset) return;
    const uint64_t pat64 = (static_cast<uint64_t>(pattern) << 32) | pattern;
    uint64_t off = 0;

    while (((vramByteOffset + off) & 7ull) != 0ull && off + 4ull <= sizeBytes) {
        *reinterpret_cast<volatile uint32_t *>(ctx.bar0 + vramByteOffset + off) = pattern;
        off += 4ull;
    }
    while (off + 8ull <= sizeBytes) {
        *reinterpret_cast<volatile uint64_t *>(ctx.bar0 + vramByteOffset + off) = pat64;
        off += 8ull;
    }
    while (off + 4ull <= sizeBytes) {
        *reinterpret_cast<volatile uint32_t *>(ctx.bar0 + vramByteOffset + off) = pattern;
        off += 4ull;
    }
    storeFence();
}

// ---- BAR2 Doorbell aperture ----

static inline uint32_t RDOORBELL32(const DeviceContext &ctx, uint64_t byteOffset) {
    if (!ctx.bar2 || byteOffset > ctx.bar2Size || (ctx.bar2Size - byteOffset) < 4u) return 0xFFFFFFFFu;
    return *reinterpret_cast<const volatile uint32_t *>(
        reinterpret_cast<const volatile uint8_t *>(ctx.bar2) + byteOffset);
}

static inline void WDOORBELL32(const DeviceContext &ctx, uint64_t byteOffset, uint32_t value) {
    if (!ctx.bar2 || (byteOffset & 3ull) != 0ull) return;
    if (byteOffset > ctx.bar2Size || (ctx.bar2Size - byteOffset) < 4ull) return;
    storeFence();
    *reinterpret_cast<volatile uint32_t *>(ctx.bar2 + byteOffset) = value;
    storeFence();
}

static inline void WDOORBELL64(const DeviceContext &ctx, uint64_t byteOffset, uint64_t value) {
    if (!ctx.bar2 || (byteOffset & 7ull) != 0ull) return;
    if (byteOffset > ctx.bar2Size || (ctx.bar2Size - byteOffset) < 8ull) return;
    storeFence();
    *reinterpret_cast<volatile uint64_t *>(ctx.bar2 + byteOffset) = value;
    storeFence();
}

// ---- Indirect VRAM access via MM_INDEX / MM_INDEX_HI / MM_DATA ----

static inline uint32_t RVRAM32_via_mm(const DeviceContext &ctx, uint64_t pos) {
    if (!ctx.mmIndexLock) return 0xFFFFFFFFu;
    constexpr uint32_t mmMM_INDEX    = 0x0u;
    constexpr uint32_t mmMM_DATA     = 0x1u;
    constexpr uint32_t mmMM_INDEX_HI = 0x6u;
    IOLockLock(ctx.mmIndexLock);
    WREG32(ctx, mmMM_INDEX, static_cast<uint32_t>(pos & 0x7FFFFFFCull) | 0x80000000u);
    WREG32(ctx, mmMM_INDEX_HI, static_cast<uint32_t>(pos >> 31));
    const uint32_t v = RREG32(ctx, mmMM_DATA);
    IOLockUnlock(ctx.mmIndexLock);
    return v;
}

static inline void WVRAM32_via_mm(const DeviceContext &ctx, uint64_t pos, uint32_t value) {
    if (!ctx.mmIndexLock) return;
    constexpr uint32_t mmMM_INDEX    = 0x0u;
    constexpr uint32_t mmMM_DATA     = 0x1u;
    constexpr uint32_t mmMM_INDEX_HI = 0x6u;
    IOLockLock(ctx.mmIndexLock);
    WREG32(ctx, mmMM_INDEX, static_cast<uint32_t>(pos & 0x7FFFFFFCull) | 0x80000000u);
    WREG32(ctx, mmMM_INDEX_HI, static_cast<uint32_t>(pos >> 31));
    WREG32(ctx, mmMM_DATA, value);
    IOLockUnlock(ctx.mmIndexLock);
}

// ---- SMN and PCIe-Port indirect register access ----

static inline uint32_t SMN_RREG32(const DeviceContext &ctx, uint32_t smnRegDword) {
    const uint32_t idxReg = ctx.ip.isResolved(IPBlock::NBIO, 0)
        ? SOC15_REG_OFFSET_BIDX(ctx, IPBlock::NBIO, 0, NBIORegs::BIF_BX1_PCIE_INDEX2)
        : NBIORegs::BIF_BX1_PCIE_INDEX2;
    const uint32_t datReg = ctx.ip.isResolved(IPBlock::NBIO, 0)
        ? SOC15_REG_OFFSET_BIDX(ctx, IPBlock::NBIO, 0, NBIORegs::BIF_BX1_PCIE_DATA2)
        : NBIORegs::BIF_BX1_PCIE_DATA2;
    WREG32(ctx, idxReg, smnRegDword << 2);
    (void)RREG32(ctx, idxReg);
    return RREG32(ctx, datReg);
}

static inline void SMN_WREG32(const DeviceContext &ctx, uint32_t smnRegDword, uint32_t value) {
    const uint32_t idxReg = ctx.ip.isResolved(IPBlock::NBIO, 0)
        ? SOC15_REG_OFFSET_BIDX(ctx, IPBlock::NBIO, 0, NBIORegs::BIF_BX1_PCIE_INDEX2)
        : NBIORegs::BIF_BX1_PCIE_INDEX2;
    const uint32_t datReg = ctx.ip.isResolved(IPBlock::NBIO, 0)
        ? SOC15_REG_OFFSET_BIDX(ctx, IPBlock::NBIO, 0, NBIORegs::BIF_BX1_PCIE_DATA2)
        : NBIORegs::BIF_BX1_PCIE_DATA2;
    WREG32(ctx, idxReg, smnRegDword << 2);
    (void)RREG32(ctx, idxReg);
    WREG32(ctx, datReg, value);
    (void)RREG32(ctx, datReg);
}

static inline uint32_t PCIE_PORT_RREG32(const DeviceContext &ctx, uint32_t portRegDword) {
    if (!ctx.ip.isResolved(IPBlock::NBIO, 1)) return 0xFFFFFFFFu;
    const uint32_t idxReg = SOC15_REG_OFFSET_BIDX(ctx, IPBlock::NBIO, 1, NBIORegs::BIF_BX_PF1_RSMU_INDEX);
    const uint32_t datReg = SOC15_REG_OFFSET_BIDX(ctx, IPBlock::NBIO, 1, NBIORegs::BIF_BX_PF1_RSMU_DATA);
    WREG32(ctx, idxReg, portRegDword << 2);
    (void)RREG32(ctx, idxReg);
    return RREG32(ctx, datReg);
}

static inline void PCIE_PORT_WREG32(const DeviceContext &ctx, uint32_t portRegDword, uint32_t value) {
    if (!ctx.ip.isResolved(IPBlock::NBIO, 1)) return;
    const uint32_t idxReg = SOC15_REG_OFFSET_BIDX(ctx, IPBlock::NBIO, 1, NBIORegs::BIF_BX_PF1_RSMU_INDEX);
    const uint32_t datReg = SOC15_REG_OFFSET_BIDX(ctx, IPBlock::NBIO, 1, NBIORegs::BIF_BX_PF1_RSMU_DATA);
    WREG32(ctx, idxReg, portRegDword << 2);
    (void)RREG32(ctx, idxReg);
    WREG32(ctx, datReg, value);
    (void)RREG32(ctx, datReg);
}

// ---- HDP (Host Data Path) flush with cached BAR5 remap offset ----

static inline void amdgpu_hdp_flush_invalidate_cache(const DeviceContext &ctx) {
    __atomic_store_n(&ctx.hdpFlushRemapOff, 0u, __ATOMIC_RELEASE);
}

static inline uint32_t amdgpu_hdp_resolve_flush_dword(const DeviceContext &ctx) {
    uint32_t cached = __atomic_load_n(&ctx.hdpFlushRemapOff, __ATOMIC_ACQUIRE);
    if (cached != 0u) return cached;

    uint32_t remapByte = 0u;
    if (ctx.ip.isResolved(IPBlock::NBIO, 2)) {
        const uint32_t reg = SOC15_REG_OFFSET_BIDX(
            ctx, IPBlock::NBIO, 2, NBIORegs::BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL);
        const uint32_t raw = RREG32(ctx, reg);
        if (raw != 0xFFFFFFFFu) {
            remapByte = raw & 0x0007FFFCu;
        }
    }
    if (remapByte == 0u && ctx.rmmioSize >= 0x44004u) {
        remapByte = 0x44000u;
    }
    const uint32_t dword = remapByte >> 2;
    if (dword != 0u && static_cast<uint64_t>(dword) * 4ull + 4ull <= ctx.rmmioSize) {
        __atomic_store_n(&ctx.hdpFlushRemapOff, dword, __ATOMIC_RELEASE);
        return dword;
    }
    return 0u;
}

static inline void amdgpu_hdp_flush(const DeviceContext &ctx) {
    storeFence();
    const uint32_t flushDword = amdgpu_hdp_resolve_flush_dword(ctx);
    if (flushDword != 0u) {
        WREG32(ctx, flushDword, 0u);
    }
    (void)RREG32(ctx, BootstrapRegs::RCC_CONFIG_MEMSIZE);
}

// HDP 7.0 delegates read-cache invalidation to NBIF 6.3.1 (NBIO BASE_IDX 2):
// BIF_BX_PF0_HDP_MEM_COHERENCY_INVALIDATE_ONLY_CNTL (0x00FA), with fallback
// to the remapped combined flush+invalidate register if NBIO seg2 is unresolved.
static inline uint32_t amdgpu_hdp_resolve_invalidate_dword(const DeviceContext &ctx) {
    if (ctx.ip.isResolved(IPBlock::NBIO, 2)) {
        const uint32_t dword = SOC15_REG_OFFSET_BIDX(
            ctx, IPBlock::NBIO, 2, NBIORegs::BIF_BX_PF0_HDP_MEM_COHERENCY_INVALIDATE_ONLY_CNTL);
        if (dword != 0u && static_cast<uint64_t>(dword) * 4ull + 4ull <= ctx.rmmioSize) {
            return dword;
        }
    }
    return amdgpu_hdp_resolve_flush_dword(ctx);
}

static inline void amdgpu_hdp_invalidate(const DeviceContext &ctx) {
    const uint32_t invDword = amdgpu_hdp_resolve_invalidate_dword(ctx);
    if (invDword != 0u) {
        WREG32(ctx, invDword, 0u);
    }
    (void)RREG32(ctx, BootstrapRegs::RCC_CONFIG_MEMSIZE);
}

// ---- Polling helpers ----

// Canonical sleep-based poll preserved for callers expecting fixed 1 ms step accounting.
static inline bool poll_reg(const DeviceContext &ctx, uint32_t reg, uint32_t mask, uint32_t expected,
                            uint64_t timeout_us, uint32_t *outValue = nullptr) {
    if (pcie_link_lost(ctx) || !ctx.rmmio) {
        if (outValue) *outValue = 0xFFFFFFFFu;
        return false;
    }
    uint64_t elapsed_us = 0; uint32_t v = 0;
    while (true) {
        v = RREG32(ctx, reg);
        if (outValue) *outValue = v;
        if (pcie_check_mmio_val(ctx, reg, v)) return false;
        if ((v & mask) == expected) return true;
        if (elapsed_us >= timeout_us) return false;
        IOSleep(1); elapsed_us += 1000;
    }
}

// Two-tier adaptive wait: spins briefly with IODelay (10 -> 25 -> 50 us) during the
// first 500 us so sub-millisecond mailbox/HW responses avoid a 1 ms sleep floor, then
// yields via IOSleep(1) for long operations.
static inline uint32_t adaptive_wait_step_us(uint64_t elapsed_us) {
#ifdef KERNEL
    if (elapsed_us < 100ull) { IODelay(10); return 10u; }
    if (elapsed_us < 250ull) { IODelay(25); return 25u; }
    if (elapsed_us < 500ull) { IODelay(50); return 50u; }
#else
    (void)elapsed_us;
#endif
    IOSleep(1);
    return 1000u;
}

static inline bool poll_reg_adaptive(const DeviceContext &ctx, uint32_t reg,
                                     uint32_t mask, uint32_t expected,
                                     uint64_t timeout_us, uint32_t *outValue = nullptr) {
    if (pcie_link_lost(ctx) || !ctx.rmmio) {
        if (outValue) *outValue = 0xFFFFFFFFu;
        return false;
    }
    uint64_t elapsed_us = 0;
    while (true) {
        const uint32_t v = RREG32(ctx, reg);
        if (outValue) *outValue = v;
        if (pcie_check_mmio_val(ctx, reg, v)) return false;
        if ((v & mask) == expected) return true;
        if (elapsed_us >= timeout_us) return false;
        elapsed_us += adaptive_wait_step_us(elapsed_us);
    }
}

static inline kern_return_t poll_psp_response(const DeviceContext &ctx, uint32_t reg,
                                              uint32_t mask, uint32_t expected,
                                              uint64_t timeout_us, uint32_t *outValue = nullptr) {
    constexpr uint32_t kPSPStatusMask = 0x0000FFFFu;
    if (pcie_link_lost(ctx)) {
        if (outValue) *outValue = 0xFFFFFFFFu;
        return kIOReturnNotAttached;
    }
    if (!ctx.rmmio) {
        if (outValue) *outValue = 0xFFFFFFFFu;
        return kIOReturnNoDevice;
    }
    uint64_t elapsed_us = 0;
    while (true) {
        const uint32_t v = RREG32(ctx, reg);
        if (outValue) *outValue = v;
        if (pcie_check_mmio_val(ctx, reg, v)) return kIOReturnNotAttached;
        if (v == 0xFFFFFFFFu) return kIOReturnNoDevice;
        if ((v & 0x80000000u) != 0u && (v & kPSPStatusMask) != 0u) return kIOReturnIOError;
        if ((v & mask) == expected) return kIOReturnSuccess;
        if (elapsed_us >= timeout_us) return kIOReturnTimeout;
        elapsed_us += adaptive_wait_step_us(elapsed_us);
    }
}

} // namespace amdgpu
