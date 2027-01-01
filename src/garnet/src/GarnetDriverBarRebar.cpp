// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDriverBarRebar.cpp: PCI BAR5/BAR2/BAR0 mapping with ReBAR planning and
// fail-closed cross-check, 3-point BAR0-vs-MM-window verification, EFI RAM-top
// & sibling PCI BAR latching, IA32_PAT PA6=WC opt-in restore, PCIe AtomicOp
// enable/restore, and VFCT/AtomBIOS board validation.

#include "GarnetDriver.hpp"

#include <i386/proc_reg.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <pexpert/i386/boot.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "regs.hpp"
#include "amd/amdgpu_log.h"
#include "amd/amdgpu_sysmem.h"
#include "amd/native_hostimport_pure.h"
#include "amd/native_s1c.h"
#include "amd/pat_diag_pure.h"
#include "amd/ramtop_pure.h"
#include "dcn/dcn41_atom_pure.h"
#include "dcn/dp_edid_aux.h"
#include "dcn/primary_fb_pure.h"

namespace {

uint32_t read_pci_cfg32(IOPCIDevice *pci, uint32_t off) {
    return off >= 0x100u ? pci->extendedConfigRead32(off)
                         : pci->configRead32(static_cast<UInt8>(off));
}

} // namespace

// ---- Low-level BAR5 MMIO and indexed VRAM window ---------------------------
uint32_t GarnetDriver::mmioRead32(uint32_t regDw) const {
    if (!mmioBase || (static_cast<uint64_t>(regDw) + 1ull) * 4ull > bar5Size) return 0xFFFFFFFFu;
    return mmioBase[regDw];
}

void GarnetDriver::mmioWrite32(uint32_t regDw, uint32_t val) const {
    if (!mmioBase || (static_cast<uint64_t>(regDw) + 1ull) * 4ull > bar5Size) return;
    mmioBase[regDw] = val;
}

bool GarnetDriver::vramReadMM(uint64_t vramOffset, uint32_t *dst, uint32_t dwords) {
    if (!mmioBase || !dst || dwords == 0u || (vramOffset & 3ull) != 0ull) return false;
    const uint64_t bytes = static_cast<uint64_t>(dwords) * 4ull;
    const uint64_t vramSize = (bringup.gmc.real_vram_size != 0ull)
                                  ? bringup.gmc.real_vram_size
                                  : (static_cast<uint64_t>(vramMB) << 20);
    if (vramSize == 0ull || vramOffset > vramSize || bytes > vramSize - vramOffset) return false;
    if (gVramMmLock) IOLockLock(gVramMmLock);
    if (gMmIndexWindowLock) IOLockLock(gMmIndexWindowLock);
    uint32_t lastHi = ~0u;
    for (uint32_t i = 0u; i < dwords; ++i) {
        const uint64_t addr = vramOffset + static_cast<uint64_t>(i) * 4ull;
        const uint32_t lo = static_cast<uint32_t>(addr & 0x7FFFFFFFull) | rdna4::regs::kMmIndexVramBit;
        const uint32_t hi = static_cast<uint32_t>(addr >> 31);
        if (hi != lastHi) {
            mmioWrite32(rdna4::regs::kMmIndexHi, hi);
            lastHi = hi;
        }
        mmioWrite32(rdna4::regs::kMmIndex, lo);
        dst[i] = mmioRead32(rdna4::regs::kMmData);
    }
    if (gMmIndexWindowLock) IOLockUnlock(gMmIndexWindowLock);
    if (gVramMmLock) IOLockUnlock(gVramMmLock);
    return true;
}

bool GarnetDriver::vramWriteMM(uint64_t vramOffset, const uint32_t *src, uint32_t dwords) {
    if (!mmioBase || !src || dwords == 0u || (vramOffset & 3ull) != 0ull) return false;
    const uint64_t bytes = static_cast<uint64_t>(dwords) * 4ull;
    const uint64_t vramSize = (bringup.gmc.real_vram_size != 0ull)
                                  ? bringup.gmc.real_vram_size
                                  : (static_cast<uint64_t>(vramMB) << 20);
    if (vramSize == 0ull || vramOffset > vramSize || bytes > vramSize - vramOffset) return false;
    if (gVramMmLock) IOLockLock(gVramMmLock);
    if (gMmIndexWindowLock) IOLockLock(gMmIndexWindowLock);
    uint32_t lastHi = ~0u;
    for (uint32_t i = 0u; i < dwords; ++i) {
        const uint64_t addr = vramOffset + static_cast<uint64_t>(i) * 4ull;
        const uint32_t lo = static_cast<uint32_t>(addr & 0x7FFFFFFFull) | rdna4::regs::kMmIndexVramBit;
        const uint32_t hi = static_cast<uint32_t>(addr >> 31);
        if (hi != lastHi) {
            mmioWrite32(rdna4::regs::kMmIndexHi, hi);
            lastHi = hi;
        }
        mmioWrite32(rdna4::regs::kMmIndex, lo);
        mmioWrite32(rdna4::regs::kMmData, src[i]);
    }
    if (gMmIndexWindowLock) IOLockUnlock(gMmIndexWindowLock);
    if (gVramMmLock) IOLockUnlock(gVramMmLock);
    return true;
}

bool GarnetDriver::vramWrite(uint64_t vramOffset, const void *src, size_t len) {
    if (!vramMapBase || !src || len == 0u || bar0Limit == 0ull) return false;
    if (vramOffset > bar0Limit || len > bar0Limit - vramOffset) return false;
    const uint8_t *s = static_cast<const uint8_t *>(src);
    volatile uint8_t *d = vramMapBase + vramOffset;
    size_t i = 0u;
    for (; i + 4u <= len; i += 4u) {
        uint32_t w = 0u;
        __builtin_memcpy(&w, s + i, 4u);
        *reinterpret_cast<volatile uint32_t *>(d + i) = w;
    }
    for (; i < len; ++i) d[i] = s[i];
    __asm__ volatile("sfence" ::: "memory");
    return true;
}

bool GarnetDriver::consoleWrite(uint64_t consoleOff, const void *src, size_t len) {
    uint64_t off = 0ull, clen = 0ull;
    if (!consoleGeometry(&off, &clen, nullptr, nullptr, nullptr)) return false;
    if (len == 0u || consoleOff > clen || len > clen - consoleOff) return false;
    // Shared fast lease coexists with VBL IRQ / cursor while still serializing against exclusive modeset/S3.
    rdna4_display_fast_txn txn(false);
    if (!txn.ok) return false;
    return vramWrite(off + consoleOff, src, len);
}

// ---- PCI BAR mapping & ReBAR fail-closed planning --------------------------
bool GarnetDriver::mapBars() {
    if (!pciDevice) return false;

    // 1. BAR5: register MMIO aperture.
    bar5Map = pciDevice->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5, kIOMapInhibitCache);
    if (!bar5Map) {
        RDNA4LOG("bar: BAR5 map failed");
        return false;
    }
    bar5Phys = bar5Map->getPhysicalAddress();
    bar5Size = bar5Map->getLength();
    mmioBase = reinterpret_cast<volatile uint32_t *>(bar5Map->getVirtualAddress());

    // Read NBIF VRAM size (in MiB) directly via BAR5.
    const uint32_t memSz = mmioRead32(rdna4::regs::kRccConfigMemsize);
    vramMB = (memSz != 0u && memSz != 0xFFFFFFFFu) ? memSz : 0u;

    // 2. BAR2: doorbell aperture (cross-check IOPCIFamily vs config space before mapping).
    if (IODeviceMemory *bar2Desc = pciDevice->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2)) {
        const uint32_t b2Lo = pciDevice->configRead32(kIOPCIConfigBaseAddress2);
        const uint32_t b2Hi = ((b2Lo & 0x6u) == 0x4u) ? pciDevice->configRead32(kIOPCIConfigBaseAddress3) : 0u;
        const uint64_t cfgBar2 = rdna4rebar::cfg_bar_addr(b2Lo, b2Hi);
        if (rdna4rebar::bar_addr_agree(static_cast<uint64_t>(bar2Desc->getPhysicalAddress()), cfgBar2)) {
            bar2Map = bar2Desc->map(kIOMapInhibitCache);
            if (bar2Map) {
                bar2Phys = bar2Map->getPhysicalAddress();
                bar2Size = bar2Map->getLength();
                doorbellBase = reinterpret_cast<volatile uint32_t *>(bar2Map->getVirtualAddress());
            }
        } else {
            RDNA4LOG("bar: BAR2 refused (desc=%#llx cfg=%#llx)",
                     (unsigned long long)bar2Desc->getPhysicalAddress(), (unsigned long long)cfgBar2);
        }
    }

    // 3. BAR0: VRAM aperture with strict ReBAR cross-check, overlap check, and fallback planning.
    IODeviceMemory *bar0Desc = pciDevice->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!bar0Desc) {
        RDNA4LOG("bar: BAR0 descriptor missing");
        return false;
    }
    const uint64_t descPhys = bar0Desc->getPhysicalAddress();
    const uint64_t descLen  = bar0Desc->getLength();

    const uint32_t b0Lo = pciDevice->configRead32(kIOPCIConfigBaseAddress0);
    const uint32_t b0Hi = ((b0Lo & 0x6u) == 0x4u) ? pciDevice->configRead32(kIOPCIConfigBaseAddress1) : 0u;
    const uint64_t cfgPhys = rdna4rebar::cfg_bar_addr(b0Lo, b0Hi);

    const rdna4rebar::Census census = rdna4rebar::census_read(
        [this](uint32_t off) -> uint32_t { return read_pci_cfg32(pciDevice, off); });
    const int rebarIdx = census.found ? rdna4rebar::census_entry(census, 0u) : -1;
    const uint64_t rebarBytes = (rebarIdx >= 0) ? rdna4rebar::entry_bytes(census.e[rebarIdx].ctrlReg) : 0ull;
    rebarFound = census.found && rebarIdx >= 0;
    rebarMask  = rebarFound ? (census.e[rebarIdx].capReg >> 4) : 0u;
    rebarCurMB = static_cast<uint32_t>(rebarBytes >> 20);

    setProperty("ReBAR,Found", census.found);
    setProperty("ReBAR,CapOffset", static_cast<uint64_t>(census.capOff), 32);
    if (rebarIdx >= 0) {
        setProperty("ReBAR,BAR0,SupportedMask", static_cast<uint64_t>(rebarMask), 32);
        setProperty("ReBAR,BAR0,CurrentMB", static_cast<uint64_t>(rebarCurMB), 32);
    }

    // Cross-check hardware ReBAR capability and config-space address against IOPCIFamily.
    const rdna4rebar::LatchOut u = rdna4rebar::bar0_latch(descPhys, descLen, cfgPhys, rebarBytes);
    amdgpu::n1c_latch_bar0_conflict(u.conflict);
    if (u.conflict) {
        RDNA4LOG("bar: CONFLICT desc=%#llx+%#llx cfg=%#llx rebar=%#llx",
                 (unsigned long long)descPhys, (unsigned long long)descLen,
                 (unsigned long long)cfgPhys, (unsigned long long)rebarBytes);
    }

    uint64_t otherBases[2] {};
    uint64_t otherLens[2] {};
    uint32_t otherN = 0u;
    if (bar2Phys && bar2Size) { otherBases[otherN] = bar2Phys; otherLens[otherN] = bar2Size; ++otherN; }
    if (bar5Phys && bar5Size) { otherBases[otherN] = bar5Phys; otherLens[otherN] = bar5Size; ++otherN; }

    uint32_t fullBarArg = 1u;
    const bool fullBarPresent = PE_parse_boot_argn("garnet-full-bar", &fullBarArg, sizeof(fullBarArg));
    const bool fullBar = rdna4rebar::full_bar_enabled(fullBarPresent, fullBarArg);
    const uint64_t mapCeiling = rdna4rebar::map_cap_for(fullBar);

    rdna4rebar::PlanIn pin {};
    pin.ioLen          = descLen;
    pin.ioAddr         = descPhys;
    pin.cfgAddr        = cfgPhys != 0ull ? cfgPhys : descPhys;
    pin.rebarPresent   = (rebarIdx >= 0);
    pin.rebarBytes     = rebarBytes;
    pin.vramBytes      = static_cast<uint64_t>(vramMB) << 20;
    pin.hiReserve      = amdgpu::kVramHiTotalReserve;
    pin.mapCap         = mapCeiling;
    pin.requireFullBar = fullBar;
    pin.barOverlap     = rdna4rebar::bar_overlaps_any(descPhys, descLen, otherBases, otherLens, otherN);

    fullBarFallback = false;
    fullBarRefusal  = rdna4rebar::kOk;
    const rdna4rebar::PlanOut plan = rdna4rebar::plan_bar0_with_fallback(pin, &fullBarFallback, &fullBarRefusal);
    bar0Plan = pin;
    setProperty("BAR0,FullFallback", fullBarFallback);
    setProperty("BAR0,FullRefusalReason", static_cast<uint64_t>(fullBarRefusal), 32);

    if (!plan.ok) {
        RDNA4LOG("bar: BAR0 plan refused reason=%u desc=%#llx+%#llx",
                 plan.reason, (unsigned long long)descPhys, (unsigned long long)descLen);
        return false;
    }

    bar0WC = false;
    const uint64_t winLen = plan.mapLen;
    if (winLen < descLen) {
        IODeviceMemory *sub = IODeviceMemory::withSubRange(bar0Desc, 0, static_cast<IOByteCount>(winLen));
        if (sub) {
            bar0Map = sub->map(kIOMapWriteCombineCache);
            if (bar0Map) {
                bar0WC = true;
            } else {
                bar0Map = sub->map(kIOMapInhibitCache);
            }
            sub->release();
        }
    } else {
        bar0Map = pciDevice->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapWriteCombineCache);
        if (bar0Map) {
            bar0WC = true;
        } else {
            bar0Map = pciDevice->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
        }
    }
    if (!bar0Map) {
        RDNA4LOG("bar: BAR0 map failed (winLen=%#llx)", (unsigned long long)winLen);
        return false;
    }

    const uint64_t mapLen = bar0Map->getLength();
    bar0Phys    = cfgPhys != 0ull ? cfgPhys : bar0Map->getPhysicalAddress();
    bar0Size    = descLen;
    bar0Limit   = plan.vramLimit;
    if (bar0Limit == 0ull || bar0Limit > mapLen) bar0Limit = mapLen;
    vramMapBase = reinterpret_cast<volatile uint8_t *>(bar0Map->getVirtualAddress());

    setProperty("BAR0,SizeMB", bar0Size >> 20, 64);
    setProperty("BAR0,FullMode", rdna4rebar::is_full_bar_aperture(bar0Size, bar0Limit));

    RDNA4LOG("bar: BAR0=%#llx+%#llx (mapped=%#llx, limit=%#llx, %s) BAR2=%#llx+%#llx BAR5=%#llx+%#llx vramMB=%u",
             (unsigned long long)bar0Phys, (unsigned long long)bar0Size,
             (unsigned long long)mapLen, (unsigned long long)bar0Limit,
             bar0WC ? "WC" : "UC",
             (unsigned long long)bar2Phys, (unsigned long long)bar2Size,
             (unsigned long long)bar5Phys, (unsigned long long)bar5Size, vramMB);
    return true;
}

void GarnetDriver::unmapBars() {
    bar0WC       = false;
    bar0Verified = false;
    mmioBase     = nullptr;
    doorbellBase = nullptr;
    vramMapBase  = nullptr;
    if (bar0Map) { bar0Map->release(); bar0Map = nullptr; }
    if (bar2Map) { bar2Map->release(); bar2Map = nullptr; }
    if (bar5Map) { bar5Map->release(); bar5Map = nullptr; }
}

// ---- Boot console framebuffer discovery ------------------------------------
void GarnetDriver::locateBootFramebuffer() {
    const PE_Video &v = PE_state.video;
    rdna4fbprimary::BootConsolePlan plan = rdna4fbprimary::planBootConsole(
        bar0Phys, bar0Size,
        static_cast<uint64_t>(v.v_baseAddr),
        static_cast<uint32_t>(v.v_width),
        static_cast<uint32_t>(v.v_height),
        static_cast<uint32_t>(v.v_rowBytes));

    // OpenCore ResizeAppleGpuBars can relocate BAR0 after UEFI GOP initializes PE_state.video,
    // leaving v_baseAddr outside [bar0Phys, bar0Phys + bar0Size). Recover the live scanout
    // offset from MC_VM_FB_LOCATION_BASE and active DCN 4.01 HUBP instances.
    if (!plan.ownsBootConsole && v.v_width > 0 && v.v_height > 0 &&
        devCtx.rmmio != nullptr &&
        devCtx.ip.isResolved(amdgpu::IPBlock::MMHUB) &&
        devCtx.ip.isResolved(amdgpu::IPBlock::DMU, 2)) {
        const uint32_t row = (static_cast<uint32_t>(v.v_rowBytes) >= static_cast<uint32_t>(v.v_width) * 4u)
                                 ? static_cast<uint32_t>(v.v_rowBytes)
                                 : ((static_cast<uint32_t>(v.v_width) * 4u + 255u) & ~255u);
        const uint64_t estLen = (static_cast<uint64_t>(row) * static_cast<uint64_t>(v.v_height) + 0xFFFFull) & ~0xFFFFull;
        const uint32_t mmhubBase = devCtx.ip.getBase(amdgpu::IPBlock::MMHUB, 0);
        const uint32_t dmuSeg2   = devCtx.ip.getBase(amdgpu::IPBlock::DMU, 2);
        const uint32_t fbLocRaw  = mmioRead32(mmhubBase + amdgpu::MMHUBRegs::MMMC_VM_FB_LOCATION_BASE);
        uint64_t hubpMc[rdna4rebar::kHubpMaxInstances] {};
        for (uint32_t h = 0u; h < rdna4rebar::kHubpMaxInstances; ++h) {
            const uint32_t lo = mmioRead32(dmuSeg2 + rdna4rebar::hubp_pri_addr_lo_off(h));
            const uint32_t hi = mmioRead32(dmuSeg2 + rdna4rebar::hubp_pri_addr_hi_off(h));
            if (lo != 0xFFFFFFFFu && hi != 0xFFFFFFFFu) {
                hubpMc[h] = (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
            }
        }
        const rdna4rebar::HubpConsoleFallback fb = rdna4rebar::rebar_hubp_console_fallback(
            bar0Phys, bar0Size, estLen, fbLocRaw, hubpMc, rdna4rebar::kHubpMaxInstances);
        if (fb.found) {
            plan = rdna4fbprimary::planBootConsole(
                bar0Phys, bar0Size,
                fb.consolePhys,
                static_cast<uint32_t>(v.v_width),
                static_cast<uint32_t>(v.v_height),
                static_cast<uint32_t>(v.v_rowBytes));
            if (plan.valid && plan.ownsBootConsole) {
                RDNA4LOG("console: ReBAR BAR0 relocation recovered via HUBP%u mc=%#llx off=%#llx phys=%#llx",
                         fb.hubpIndex, (unsigned long long)fb.mcAddr,
                         (unsigned long long)fb.vramOffset, (unsigned long long)fb.consolePhys);
            }
        }
    }

    if (plan.valid && plan.ownsBootConsole) {
        bootConsoleOwned = true;
        bootFbPhys     = plan.consolePhys;
        bootFbSize     = plan.consoleLen;
        bootFbWidth    = plan.width;
        bootFbHeight   = plan.height;
        bootFbRowBytes = plan.rowBytes;
        bootFbDepth    = (v.v_depth != 0) ? static_cast<uint32_t>(v.v_depth) : 32u;
        const uint64_t consoleOff = bootFbPhys - bar0Phys;
        vramBase = rdna4fbprimary::computeEarlyVramBase(bar0Size, /*hasBootConsole=*/true,
                                                        consoleOff, bootFbSize);
        RDNA4LOG("console: phys=%#llx len=%#llx %ux%u row=%u depth=%u vramBase=%#llx fullBar=%u",
                 (unsigned long long)bootFbPhys, (unsigned long long)bootFbSize,
                 bootFbWidth, bootFbHeight, bootFbRowBytes, bootFbDepth,
                 (unsigned long long)vramBase,
                 rdna4fbprimary::isFullBarDisplayAperture(bar0Size) ? 1u : 0u);
    } else {
        bootConsoleOwned = false;
        if (plan.valid) {
            // Reserve the non-console fallback aperture strictly below vramBase (matching
            // AMDGarnetPrimaryFramebuffer::captureBootConsole) so unlit-GOP / non-console
            // cold-bringup and headless->HPD promotion can acquire display leases and register peers.
            bootFbPhys     = plan.consolePhys;
            bootFbSize     = plan.consoleLen;
            bootFbWidth    = plan.width;
            bootFbHeight   = plan.height;
            bootFbRowBytes = plan.rowBytes;
            bootFbDepth    = 32u;
        }
        vramBase = rdna4fbprimary::computeEarlyVramBase(bar0Size, /*hasBootConsole=*/false, 0ull, 0ull);
        RDNA4LOG("console: non-console GPU fallback=%#llx+%#llx vramBase=%#llx bar0=%#llx fullBar=%u",
                 (unsigned long long)bootFbPhys, (unsigned long long)bootFbSize,
                 (unsigned long long)vramBase, (unsigned long long)bar0Size,
                 rdna4fbprimary::isFullBarDisplayAperture(bar0Size) ? 1u : 0u);
    }
}

// ---- 3-point + boundary nondestructive BAR0 vs MM_INDEX/MM_DATA verification
bool GarnetDriver::verifyBar0VsMmWindow() {
    if (!vramMapBase || !mmioBase || bar0Limit < 0x20000ull) return false;
    uint64_t pts[3] {};
    if (!rdna4rebar::aperture_points(vramBase, bar0Limit, bar0Size, pts)) return false;

    const uint64_t consOff = (bootFbPhys >= bar0Phys && bootFbSize > 0ull)
                                 ? (bootFbPhys - bar0Phys)
                                 : rdna4rebar::kNoConsole;
    if (!rdna4rebar::layout_ok(consOff, bootFbSize, vramBase, pts,
                               vramBase + rdna4rebar::kVisAllocOffset, bar0Limit)) {
        RDNA4LOG("bar: aperture layout check refused");
        return false;
    }

    uint64_t extra[rdna4rebar::kMaxExtraAperturePoints] {};
    const uint32_t nExtra = rdna4rebar::aperture_boundary_points(
        vramBase, bar0Limit, bar0Size, static_cast<uint64_t>(vramMB) << 20, extra);
    if (nExtra > 0u && !rdna4rebar::layout_points_clear_console(consOff, bootFbSize, extra, nExtra)) {
        RDNA4LOG("bar: full-BAR boundary points overlap console");
        return false;
    }

    auto checkOne = [this](uint64_t off) -> bool {
        if (off + 4ull > bar0Limit) return false;
        uint32_t origMm = 0u;
        if (!vramReadMM(off, &origMm, 1u)) return false;
        volatile uint32_t *barPtr = reinterpret_cast<volatile uint32_t *>(vramMapBase + off);
        const uint32_t origBar = *barPtr;
        if (origBar != origMm) return false;

        const uint32_t testVal = origBar ^ 0x5A3C96A5u;
        *barPtr = testVal;
        __asm__ volatile("sfence" ::: "memory");
        uint32_t readMm = 0u;
        const bool rdOk = vramReadMM(off, &readMm, 1u);
        *barPtr = origBar;
        __asm__ volatile("sfence" ::: "memory");
        const uint32_t back = *barPtr;
        if (!rdOk || readMm != testVal || back != origBar) {
            RDNA4LOG("bar: aperture check/RESTORE FAILED at off=%#llx", (unsigned long long)off);
            return false;
        }
        return true;
    };

    bool all = true;
    for (uint32_t i = 0u; i < 3u; ++i) all = checkOne(pts[i]) && all;
    for (uint32_t i = 0u; i < nExtra; ++i) all = checkOne(extra[i]) && all;
    return all;
}

// ---- Latch sibling PCI BARs & EFI RAM-top ceiling for BoImportHost ---------
void GarnetDriver::latchHostRamTopAndPciBars() {
    // Allocate BAR collection buffers on heap to stay well under -Wframe-larger-than=3072.
    constexpr uint32_t kCap = rdna4native::s1c::kMaxPciBars;
    uint64_t *bases = static_cast<uint64_t *>(IOMalloc(static_cast<size_t>(kCap) * sizeof(uint64_t)));
    uint64_t *sizes = static_cast<uint64_t *>(IOMalloc(static_cast<size_t>(kCap) * sizeof(uint64_t)));
    uint32_t n = 0u;

    auto addBar = [&](uint64_t base, uint64_t size) {
        if (!bases || !sizes || base == 0ull || size == 0ull || n >= kCap) return;
        for (uint32_t i = 0u; i < n; ++i) {
            if (bases[i] == base && sizes[i] == size) return;
        }
        bases[n] = base;
        sizes[n] = size;
        ++n;
    };

    // 1. Always latch this GPU's own BAR0/BAR2/BAR5 first.
    addBar(bar0Phys, bar0Size);
    addBar(bar2Phys, bar2Size);
    addBar(bar5Phys, bar5Size);

    // 2. Enumerate sibling/host IOPCIDevice memory BARs so low-RAM hosts (<32 GiB)
    //    and multi-GPU/NVMe/TB topologies never admit PCI MMIO via BoImportHost.
    if (bases && sizes) {
        if (OSDictionary *match = IOService::serviceMatching("IOPCIDevice")) {
            if (OSIterator *it = IOService::getMatchingServices(match)) {
                while (OSObject *obj = it->getNextObject()) {
                    if (n >= kCap) break;
                    auto *dev = OSDynamicCast(IOPCIDevice, obj);
                    if (!dev || dev == pciDevice) continue;
                    const uint32_t cnt = dev->getDeviceMemoryCount();
                    const uint32_t lim = cnt < 6u ? cnt : 6u;
                    for (uint32_t i = 0u; i < lim && n < kCap; ++i) {
                        IODeviceMemory *dm = dev->getDeviceMemoryWithIndex(i);
                        if (!dm) continue;
                        const uint64_t p = static_cast<uint64_t>(dm->getPhysicalAddress());
                        const uint64_t l = static_cast<uint64_t>(dm->getLength());
                        if (p >= 0x100000ull && l >= 4096ull) {
                            addBar(p, l);
                        }
                    }
                }
                it->release();
            }
            match->release();
        }
        amdgpu::n1c_latch_pci_bars(bases, sizes, n);
    } else {
        uint64_t fbBases[3] { bar0Phys, bar2Phys, bar5Phys };
        uint64_t fbSizes[3] { bar0Size, bar2Size, bar5Size };
        amdgpu::n1c_latch_pci_bars(fbBases, fbSizes, 3u);
    }
    if (bases) IOFree(bases, static_cast<size_t>(kCap) * sizeof(uint64_t));
    if (sizes) IOFree(sizes, static_cast<size_t>(kCap) * sizeof(uint64_t));

    // 3. Feed EFI-derived RAM top (clamped to 44-bit GFX12 DMA ceiling) to BoImportHost.
    //    When the EFI memory map is unavailable, avoid forcing a 32 GiB floor on 8/16 GiB hosts.
    extern uint64_t max_mem;
    uint64_t top = amdgpu::sysmem_ramtop_derived_or_zero();
    if (top == 0ull) {
        if (max_mem > 0ull && max_mem <= RDNA4_RT_DMA_CEILING - (4ull << 30)) {
            top = max_mem + (4ull << 30);
        } else if (max_mem > 0ull) {
            top = RDNA4_RT_DMA_CEILING;
        } else {
            top = RDNA4_RT_LEGACY_TOP;
        }
    }
    if (top > RDNA4_RT_DMA_CEILING) top = RDNA4_RT_DMA_CEILING;
    amdgpu::n1c_set_host_dram_top(top);
    RDNA4LOG("sysmem: latched %u PCI BAR(s), hostDramTop=%#llx (efi=%u)",
             n, (unsigned long long)top,
             amdgpu::sysmem_ramtop_derived_or_zero() != 0ull ? 1u : 0u);
}

// ---- IA32_PAT PA6=WC restoration (default ON; `garnet-pat-wc=0` disables) ---
// Intel SDM Vol. 3A 11.12.4: SMP rendezvous with wbinvd / rdmsr / patch / wrmsr / wbinvd.
extern "C" void mp_rendezvous_no_intrs(void (*action_func)(void *), void *arg);

namespace {

inline uint64_t read_ia32_pat_msr() {
    uint32_t lo = 0u, hi = 0u;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(garnetpat::kIa32PatMsr));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

inline void write_ia32_pat_msr(uint64_t val) {
    const uint32_t lo = static_cast<uint32_t>(val & 0xFFFFFFFFull);
    const uint32_t hi = static_cast<uint32_t>(val >> 32);
    __asm__ volatile("wrmsr" : : "c"(garnetpat::kIa32PatMsr), "a"(lo), "d"(hi) : "memory");
}

inline uint64_t read_cr0() {
    uint64_t val = 0ull;
    __asm__ volatile("mov %%cr0, %0" : "=r"(val));
    return val;
}

inline void write_cr0(uint64_t val) {
    __asm__ volatile("mov %0, %%cr0" : : "r"(val) : "memory");
}

inline uint64_t read_cr3() {
    uint64_t val = 0ull;
    __asm__ volatile("mov %%cr3, %0" : "=r"(val));
    return val;
}

inline void write_cr3(uint64_t val) {
    __asm__ volatile("mov %0, %%cr3" : : "r"(val) : "memory");
}

inline uint64_t read_cr4() {
    uint64_t val = 0ull;
    __asm__ volatile("mov %%cr4, %0" : "=r"(val));
    return val;
}

inline void write_cr4(uint64_t val) {
    __asm__ volatile("mov %0, %%cr4" : : "r"(val) : "memory");
}

// Flush all local TLB entries (including global entries and all PCIDs when CR4.PGE is set)
// without touching CR4.PCIDE (clearing PCIDE while CR3[11:0] != 0 raises #GP).
inline void flush_tlb_all_local() {
    const uint64_t cr4 = read_cr4();
    if (garnetpat::cr4_has_pge(cr4)) {
        write_cr4(garnetpat::cr4_clear_pge(cr4));
        write_cr4(cr4);
    } else {
        write_cr3(garnetpat::cr3_flush_value(read_cr3()));
    }
}

struct PatRendezvousCtx {
    uint64_t beforeOr;
    uint64_t afterOr;
    uint64_t afterAnd;
    uint32_t coresSeen;
    bool     doWrite;
};

// Intel SDM Vol. 3A 11.12.4 / AMD64 APM Vol. 2 7.8.2 PAT update sequence inside
// mp_rendezvous_no_intrs (interrupts disabled and online CPUs synchronized):
//   CR0.CD=1, NW=0 -> wbinvd -> TLB flush -> wrmsr(IA32_PAT) -> wbinvd -> TLB flush -> restore CR0.
void pat_rendezvous_cb(void *arg) {
    PatRendezvousCtx *c = static_cast<PatRendezvousCtx *>(arg);
    const uint64_t before = read_ia32_pat_msr();
    __atomic_fetch_or(&c->beforeOr, before, __ATOMIC_RELAXED);
    uint64_t after = before;
    if (c->doWrite && !garnetpat::pa6_wc_active(before)) {
        const uint64_t patched = garnetpat::patch_pa6_wc(before);
        const uint64_t savedCr0 = read_cr0();
        write_cr0(garnetpat::cr0_enter_no_fill_cache(savedCr0));
        __asm__ volatile("wbinvd" ::: "memory");
        flush_tlb_all_local();
        write_ia32_pat_msr(patched);
        __asm__ volatile("wbinvd" ::: "memory");
        flush_tlb_all_local();
        write_cr0(savedCr0);
        after = read_ia32_pat_msr();
    }
    __atomic_fetch_or(&c->afterOr, after, __ATOMIC_RELAXED);
    __atomic_fetch_and(&c->afterAnd, after, __ATOMIC_RELAXED);
    __atomic_fetch_add(&c->coresSeen, 1u, __ATOMIC_RELAXED);
}

} // namespace

void GarnetDriver::configurePatWcIfRequested() {
    uint32_t arg = 1u;
    const bool present = PE_parse_boot_argn("garnet-pat-wc", &arg, sizeof(arg));
    const bool wantWrite = garnetpat::pat_wc_opt_in(present, arg);

    uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1u));
    const bool hasPat = (edx & (1u << 16)) != 0u;

    PatRendezvousCtx ctx { 0ull, 0ull, ~0ull, 0u, wantWrite && hasPat };
    if (hasPat) {
        mp_rendezvous_no_intrs(&pat_rendezvous_cb, &ctx);
    }

    const uint64_t finalMsr = ctx.afterOr;
    const bool verified = hasPat &&
                          garnetpat::all_cores_match(ctx.afterOr, ctx.afterAnd, ctx.coresSeen) &&
                          garnetpat::pa6_restore_verified(ctx.beforeOr, finalMsr);
    const char *pa6Name = garnetpat::type_name(garnetpat::entry_raw(finalMsr, 6u));
    const char *statusStr = wantWrite
        ? (verified ? garnetpat::restore_status(garnetpat::RestoreResult::Restored, finalMsr)
                    : garnetpat::restore_status(garnetpat::RestoreResult::Degraded, finalMsr))
        : garnetpat::pa6_status(finalMsr);

    static volatile uint32_t sPatRestoreCount = 0u;
    if (wantWrite && verified) {
        __atomic_fetch_add(&sPatRestoreCount, 1u, __ATOMIC_RELAXED);
    }

    setProperty("Garnet,PatMsr", finalMsr, 64);
    setProperty("Garnet,PatPA6", pa6Name ? pa6Name : "UNKNOWN");
    setProperty("Garnet,PatStatus", statusStr ? statusStr : "unknown");
    setProperty("Garnet,PatCoresVerified", static_cast<uint64_t>(ctx.coresSeen), 32);
    setProperty("Garnet,PatRestoreCount",
                static_cast<uint64_t>(__atomic_load_n(&sPatRestoreCount, __ATOMIC_RELAXED)), 32);
    RDNA4LOG("pat: cores=%u optIn=%u PA6=%s status=%s msr=%#llx",
             ctx.coresSeen, wantWrite ? 1u : 0u,
             pa6Name ? pa6Name : "?", statusStr ? statusStr : "?",
             (unsigned long long)finalMsr);
}

// ---- PCIe AtomicOp capability save / enable / restore ----------------------
void GarnetDriver::enablePcieAtomicReq() {
    if (!pciDevice) return;
    uint32_t arg = 1u;
    const bool present = PE_parse_boot_argn("garnet-pcie-atomic", &arg, sizeof(arg));
    const bool optIn = amdgpu::garnet_pcie_atomic_boot_enabled(present, arg);

    amdgpu::PcieAtomicResult res {};
    uint8_t off = 0u;
    uint16_t dc2 = 0u;
    const bool enable = amdgpu::s3_eval_pcie_atomic_chain(pciDevice, optIn, &res, &off, &dc2);

    setProperty("Garnet,PcieAtomicOps", amdgpu::garnet_pcie_atomic_status_str(res));
    if (off >= amdgpu::kPcieCapMinOffset && off <= amdgpu::kPcieCapMaxOffsetV2) {
        pcieCapOff = off;
        savedDevCtl2 = dc2;
    }

    if (!enable) {
        atomicReqEnabled = false;
        RDNA4LOG("pcie: AtomicOp NOT enabled (%s, optIn=%u, failHop=%u)",
                 amdgpu::garnet_pcie_atomic_status_str(res), optIn ? 1u : 0u, res.failingHop);
        return;
    }

    const uint8_t dc2Off = static_cast<UInt8>(off + garnets3::kPcieDevCtl2Offset);
    if ((dc2 & garnets3::kPcieDevCtl2AtomicReq) == 0u) {
        pciDevice->configWrite16(dc2Off, res.newEndpointDevCtl2);
        const uint16_t rb = pciDevice->configRead16(dc2Off);
        atomicReqEnabled = (rb != 0xFFFFu && (rb & garnets3::kPcieDevCtl2AtomicReq) != 0u);
    } else {
        atomicReqEnabled = true;
    }
    RDNA4LOG("pcie: AtomicOp %s (devCtl2=%#x enabled=%u)",
             amdgpu::garnet_pcie_atomic_status_str(res), dc2, atomicReqEnabled ? 1u : 0u);
}

void GarnetDriver::restorePcieAtomicReq() {
    if (!pciDevice || pcieCapOff < 0x40u) return;
    if ((savedDevCtl2 & garnets3::kPcieDevCtl2AtomicReq) == 0u && atomicReqEnabled) {
        pciDevice->configWrite16(static_cast<UInt8>(pcieCapOff + garnets3::kPcieDevCtl2Offset), savedDevCtl2);
    }
    atomicReqEnabled = false;
}

// ---- VFCT / AtomBIOS ROM loading & board validation ------------------------
void GarnetDriver::loadVfctAndAtomBoard() {
    if (!pciDevice) return;

    rdna4atom::PciIdentity id {};
    id.bus       = pciDevice->getBusNumber();
    id.slot      = pciDevice->getDeviceNumber();
    id.function  = pciDevice->getFunctionNumber();
    id.vendor    = pciVendor;
    id.device    = pciDeviceId;
    id.subVendor = pciDevice->configRead16(kIOPCIConfigSubSystemVendorID);
    id.subDevice = pciDevice->configRead16(kIOPCIConfigSubSystemID);

    auto adoptRom = [&](const uint8_t *romBytes, size_t romLen, const rdna4atom::Board &board, const char *src) -> bool {
        if (!romBytes || romLen < 0x4au || romLen > (4u << 20)) return false;
        uint8_t *copy = static_cast<uint8_t *>(IOMalloc(romLen));
        if (!copy) return false;
        memcpy(copy, romBytes, romLen);
        if (vfctCopy) {
            IOFree(vfctCopy, vfctSize);
        }
        vfctCopy    = copy;
        vfctSize    = romLen;
        atomBoard   = board;
        atomBoardOk = true;
        RDNA4LOG("vfct: loaded AtomBIOS ROM from %s (%zu B, ch=%u width=%uB xtal=%u kHz)",
                 src, romLen, board.channels, board.channelWidthBytes, board.crystalKhz);
        rdna4atom::DisplayTopology topo {};
        if (rdna4atom::parse_display_topology(vfctCopy, vfctSize, topo)) {
            for (uint8_t i = 0u; i < topo.count; ++i) {
                const auto &c = topo.connectors[i];
                if (c.kind != rdna4atom::ConnectorKind::DisplayPort && c.kind != rdna4atom::ConnectorKind::UsbC) continue;
                rdna4aux::setBoardDpMaxMbps(c.ddcLine, c.maxLinkRateMbps);
                RDNA4LOG("vfct: DP connector aux=%u max %u Mbps per lane", c.ddcLine, c.maxLinkRateMbps);
            }
        }
        return true;
    };

    // 1. Primary source: ACPI "VFCT" table published under AppleACPIPlatformExpert "ACPI Tables".
    OSObject *acpiProp = nullptr;
    if (OSDictionary *match = IOService::serviceMatching("AppleACPIPlatformExpert")) {
        if (IOService *expert = IOService::waitForMatchingService(match, 0)) {
            acpiProp = expert->copyProperty("ACPI Tables");
            expert->release();
        }
        match->release();
    }
    if (OSDictionary *tables = OSDynamicCast(OSDictionary, acpiProp)) {
        if (OSData *vfctData = OSDynamicCast(OSData, tables->getObject("VFCT"))) {
            const uint8_t *raw = static_cast<const uint8_t *>(vfctData->getBytesNoCopy());
            const size_t rawLen = vfctData->getLength();
            rdna4atom::Board board {};
            const uint8_t *romPtr = nullptr;
            size_t romSize = 0u;
            if (rdna4atom::extract_vfct_rom(raw, rawLen, id, board, romPtr, romSize)) {
                (void)adoptRom(romPtr, romSize, board, "ACPI-VFCT");
            }
        }
    }
    if (acpiProp) acpiProp->release();
    if (atomBoardOk) return;

    // 2. Fallback: PCI device properties ("ATY,bin_image" raw ROM or "VFCT" table/ROM).
    const char *keys[2] = { "ATY,bin_image", "VFCT" };
    for (unsigned i = 0u; i < 2u && !atomBoardOk; ++i) {
        OSObject *prop = pciDevice->copyProperty(keys[i]);
        if (OSData *data = OSDynamicCast(OSData, prop)) {
            const uint8_t *raw = static_cast<const uint8_t *>(data->getBytesNoCopy());
            const size_t rawLen = data->getLength();
            rdna4atom::Board board {};
            const uint8_t *romPtr = nullptr;
            size_t romSize = 0u;
            if (rdna4atom::extract_vfct_rom(raw, rawLen, id, board, romPtr, romSize)) {
                (void)adoptRom(romPtr, romSize, board, keys[i]);
            } else if (rdna4atom::parse_rom(raw, rawLen, id, board)) {
                const size_t parsedLen = static_cast<size_t>(raw[2]) * 512u;
                (void)adoptRom(raw, parsedLen <= rawLen ? parsedLen : rawLen, board, keys[i]);
            }
        }
        if (prop) prop->release();
    }
}
