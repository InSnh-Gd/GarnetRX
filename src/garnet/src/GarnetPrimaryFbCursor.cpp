// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbCursor.cpp: Hardware cursor VRAM slot lifecycle, ARGB staging
// and premultiplied surface packing, setCursorImage/setCursorState, DPMS
// suspend/resume, and post-modeset reprogramming on fVblOtg.

#include "GarnetPrimaryFramebufferInternal.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/graphics/IOGraphicsInterfaceTypes.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/amdgpu_gmc.h"
#include "amd/amdgpu_log.h"
#include "amd/native_s1c.h"
#include "dcn/dcn41_cursor_pure.h"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn_display_pipe.h"
#include "dcn/dcn_display_pipe_pure.h"

namespace {

uint32_t resolve_cursor_hubp(GarnetDriver *drv, uint32_t dmuSeg2, uint32_t pipe) {
    const uint32_t optcSrc = drv->mmioRead32(
        dmuSeg2 + rdna4modeset::kSeg2OptcDataSrcSel + pipe * rdna4modeset::kSeg2OdmStride);
    return rdna4dcn::resolve_hubp_from_optc_src_sel(pipe, optcSrc, rdna4cursor::kCursorMaxPipes);
}

} // namespace

bool AMDGarnetPrimaryFramebuffer::initCursorSlot(GarnetDriver *driver) {
    if (!fCursorLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return false;

    uint32_t hwCursorArg = 1u;
    if (PE_parse_boot_argn("garnet-hwcursor", &hwCursorArg, sizeof(hwCursorArg)) && hwCursorArg == 0u) {
        RDNA4LOG("primary-fb: hwcursor disabled by boot-arg garnet-hwcursor=0");
        return false;
    }

    IOLockLock(fCursorLock);
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
        IOLockUnlock(fCursorLock);
        return true;
    }
    IOLockUnlock(fCursorLock);

    // Preferred path (works before super::start() and before GarnetDriver bringup):
    // reserve the double-buffered 128 KiB (2x64 KiB) BAR0 slot after the boot console
    // aperture via plan_cursor_slot(), bounded strictly below early vramBase.
    IODeviceMemory *slotMem = nullptr;
    IOMemoryMap *slotMap = nullptr;
    amdgpu::VRAMAllocation vramAlloc {};
    uint64_t mcAddr = 0ull;
    uint32_t slotTotalBytes = 0u;
    const uint32_t pipe = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);

    if (fPci && pipe < rdna4cursor::kCursorMaxPipes && fBar0Phys && fConsolePhys && fConsoleLen >= 4096ull) {
        uint32_t lo = 0xFFFFFFFFu;
        uint32_t hi = 0xFFFFFFFFu;
        if (driver && driver->deviceContext() && driver->deviceContext()->rmmio) {
            const auto *dev = driver->deviceContext();
            const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
                                         ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
                                         : rdna4aux::kDefaultDmuSeg2Base;
            const uint32_t hubp = resolve_cursor_hubp(driver, dmuSeg2, pipe);
            if (hubp < rdna4cursor::kCursorMaxPipes) {
                lo = driver->mmioRead32(dmuSeg2 + rdna4cursor::hubp_reg(hubp, rdna4cursor::kSeg2HubpPrimaryAddr));
                hi = driver->mmioRead32(dmuSeg2 + rdna4cursor::hubp_reg(hubp, rdna4cursor::kSeg2HubpPrimaryAddrHigh));
            }
        } else if (IOMemoryMap *bar5Map = fPci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5)) {
            if (bar5Map->getVirtualAddress() && bar5Map->getLength() >= 0x40000ull) {
                const auto *rmmio = reinterpret_cast<const volatile uint32_t *>(bar5Map->getVirtualAddress());
                const uint32_t dwords = static_cast<uint32_t>(bar5Map->getLength() / 4ull);
                const uint32_t dmuSeg2 = rdna4aux::kDefaultDmuSeg2Base;
                const uint32_t optcDw = dmuSeg2 + rdna4modeset::kSeg2OptcDataSrcSel + pipe * rdna4modeset::kSeg2OdmStride;
                const uint32_t optcSrc = (optcDw < dwords) ? rmmio[optcDw] : 0xFFFFFFFFu;
                const uint32_t hubp = rdna4dcn::resolve_hubp_from_optc_src_sel(pipe, optcSrc, rdna4cursor::kCursorMaxPipes);
                if (hubp < rdna4cursor::kCursorMaxPipes) {
                    const uint32_t loDw = dmuSeg2 + rdna4cursor::hubp_reg(hubp, rdna4cursor::kSeg2HubpPrimaryAddr);
                    const uint32_t hiDw = dmuSeg2 + rdna4cursor::hubp_reg(hubp, rdna4cursor::kSeg2HubpPrimaryAddrHigh);
                    if (loDw < dwords && hiDw < dwords) {
                        lo = rmmio[loDw];
                        hi = rmmio[hiDw];
                    }
                }
            }
            bar5Map->release();
        }
        if (lo != 0xFFFFFFFFu && hi != 0xFFFFFFFFu) {
            const uint64_t primaryMc = (static_cast<uint64_t>(hi & 0xFFFFu) << 32) | lo;
            uint64_t cursorApertureLimit = fBar0Size;
            const uint64_t earlyVramBase = rdna4fbprimary::computeEarlyVramBase(
                fBar0Size, fOwnsBootConsole, fConsolePhys - fBar0Phys, fConsoleLen);
            if (earlyVramBase != 0ull && earlyVramBase < cursorApertureLimit) {
                cursorApertureLimit = earlyVramBase;
            }
            if (driver) {
                rdna4peer::Snapshot snap {};
                if (driver->snapshotDisplayState(&snap) && snap.state == rdna4peer::kStateReady &&
                    snap.bar0Phys == fBar0Phys && snap.vramLimit != 0u && snap.vramLimit < cursorApertureLimit) {
                    cursorApertureLimit = snap.vramLimit;
                }
            }
            rdna4cursor::CursorSlotPlan plan {};
            if (primaryMc && rdna4cursor::plan_cursor_slot(fBar0Phys, cursorApertureLimit,
                                                           fConsolePhys, fConsoleLen, primaryMc, &plan)) {
                IODeviceMemory *mem = IODeviceMemory::withRange(
                    static_cast<IOPhysicalAddress>(plan.physAddr), plan.sizeBytes);
                if (mem) {
                    IOMemoryMap *map = mem->map();
                    if (map && map->getVirtualAddress() && map->getLength() >= plan.sizeBytes) {
                        bzero(reinterpret_cast<void *>(map->getVirtualAddress()), plan.sizeBytes);
                        slotMem = mem;
                        slotMap = map;
                        mcAddr = plan.mcAddr;
                        slotTotalBytes = plan.sizeBytes;
                        RDNA4LOG("primary-fb: hwcursor slot pipe=%u phys=%#llx mc=%#llx size=%u",
                                 pipe, static_cast<unsigned long long>(plan.physAddr),
                                 static_cast<unsigned long long>(plan.mcAddr), plan.sizeBytes);
                    } else {
                        if (map) map->release();
                        mem->release();
                    }
                }
            }
        }
    }

    // Fallback: allocate double-buffered (128 KiB, fallback 64 KiB) slot from exclusive VRAM pool.
    if (mcAddr == 0ull && driver && driver->bringupContext() && driver->deviceContext()) {
        uint32_t allocBytes = rdna4cursor::kCursorTotalBytes;
        bool allocated = amdgpu::n1c_vram_alloc_excl(
            *driver->bringupContext(), allocBytes, rdna4cursor::kCursorSlotAlign, &vramAlloc);
        if (!allocated) {
            allocBytes = rdna4cursor::kCursorSlotBytes;
            allocated = amdgpu::n1c_vram_alloc_excl(
                *driver->bringupContext(), allocBytes, rdna4cursor::kCursorSlotAlign, &vramAlloc);
        }
        if (allocated) {
            mcAddr = vramAlloc.gpu_va;
            slotTotalBytes = allocBytes;
            RDNA4LOG("primary-fb: hwcursor VRAM pool slot pipe=%u mc=%#llx size=%u",
                     pipe, static_cast<unsigned long long>(mcAddr), slotTotalBytes);
        }
    }
    if (mcAddr == 0ull) return false;

    uint32_t *stage = static_cast<uint32_t *>(IOMalloc(rdna4cursor::kCursorSlotBytes));
    uint32_t *packed = static_cast<uint32_t *>(IOMalloc(rdna4cursor::kCursorSlotBytes));
    if (!stage || !packed) {
        if (stage) IOFree(stage, rdna4cursor::kCursorSlotBytes);
        if (packed) IOFree(packed, rdna4cursor::kCursorSlotBytes);
        if (slotMap) slotMap->release();
        if (slotMem) slotMem->release();
        if (vramAlloc.size != 0ull && driver && driver->bringupContext()) {
            amdgpu::n1c_vram_free_excl(*driver->bringupContext(), vramAlloc);
        }
        return false;
    }
    bzero(stage, rdna4cursor::kCursorSlotBytes);
    bzero(packed, rdna4cursor::kCursorSlotBytes);

    bool published = false;
    IOLockLock(fCursorLock);
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u &&
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
        fCursorVram           = vramAlloc;
        fCursorSlotMem        = slotMem;
        fCursorSlotMap        = slotMap;
        fCursorMcAddr         = mcAddr;
        fCursorSlotTotalBytes = slotTotalBytes;
        fCursorActiveSlot     = 0u;
        fCursorProgrammedSlot = 0u;
        fCursorStage          = stage;
        fCursorPacked         = packed;
        __atomic_store_n(&fCursorReady, 1u, __ATOMIC_RELEASE);
        published = true;
    }
    IOLockUnlock(fCursorLock);

    if (!published) {
        IOFree(stage, rdna4cursor::kCursorSlotBytes);
        IOFree(packed, rdna4cursor::kCursorSlotBytes);
        if (slotMap) slotMap->release();
        if (slotMem) slotMem->release();
        if (vramAlloc.size != 0ull && driver && driver->bringupContext()) {
            amdgpu::n1c_vram_free_excl(*driver->bringupContext(), vramAlloc);
        }
        return __atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u;
    }
    return true;
}

void AMDGarnetPrimaryFramebuffer::teardownCursorSlot() {
    amdgpu::VRAMAllocation a {};
    IODeviceMemory *slotMem = nullptr;
    IOMemoryMap *slotMap = nullptr;
    uint32_t *stage = nullptr;
    uint32_t *packed = nullptr;
    if (fCursorLock) {
        IOLockLock(fCursorLock);
        fCursorVisible = false;
        fCursorDpmsSuspended = false;
        fDpmsSavedCursorVisible = false;
        __atomic_store_n(&fCursorReady, 0u, __ATOMIC_RELEASE);
        a = fCursorVram;
        fCursorVram = amdgpu::VRAMAllocation{};
        slotMem = fCursorSlotMem;
        fCursorSlotMem = nullptr;
        slotMap = fCursorSlotMap;
        fCursorSlotMap = nullptr;
        fCursorMcAddr = 0ull;
        fCursorSlotTotalBytes = 0u;
        fCursorActiveSlot = 0u;
        fCursorProgrammedSlot = 0u;
        stage = fCursorStage;
        fCursorStage = nullptr;
        packed = fCursorPacked;
        fCursorPacked = nullptr;
        fCursorW = 0u;
        fCursorH = 0u;
        fCursorHotX = 0u;
        fCursorHotY = 0u;
        fCursorRawW = 0u;
        fCursorRawH = 0u;
        fCursorRawHotX = 0u;
        fCursorRawHotY = 0u;
        fCursorPackedTimingW = 0u;
        fCursorPackedTimingH = 0u;
        fCursorPackedScaledW = 0u;
        fCursorPackedScaledH = 0u;
        fCursorOdmVisMask = 0u;
        IOLockUnlock(fCursorLock);
    }
    if (stage) IOFree(stage, rdna4cursor::kCursorSlotBytes);
    if (packed) IOFree(packed, rdna4cursor::kCursorSlotBytes);
    if (slotMap) slotMap->release();
    if (slotMem) slotMem->release();
    if (a.size != 0ull) {
        if (GarnetDriver *drv = retainOwnerDriver()) {
            if (drv->bringupContext()) {
                amdgpu::n1c_vram_free_excl(*drv->bringupContext(), a);
            }
            drv->release();
        }
    }
}

void AMDGarnetPrimaryFramebuffer::disableCursorLocked(GarnetDriver *driver, bool forceHw) {
    const bool wasVisible = fCursorVisible;
    fCursorVisible = false;
    fCursorOdmVisMask = 0u;
    if (!wasVisible && !forceHw) return;

    GarnetDriver *drv = driver ? driver : retainOwnerDriver();
    const bool ownDrv = (driver == nullptr && drv != nullptr);
    if (!drv) return;
    auto *dev = drv->deviceContext();
    if (dev && dev->rmmio) {
        const uint32_t pipe = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
        const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
                                     ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
                                     : rdna4aux::kDefaultDmuSeg2Base;
        const uint32_t dmuSeg3 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 3)
                                     ? dev->ip.getBase(amdgpu::IPBlock::DMU, 3)
                                     : rdna4cursor::kDefaultDmuSeg3Base;
        rdna4_display_fast_txn txn(false, getRegistryEntryID());
        if (txn.ok) {
            struct CursorMmioCtx {
                GarnetDriver *drv;
                uint32_t      seg2;
                uint32_t      seg3;
            } mmioCtx { drv, dmuSeg2, dmuSeg3 };
            rdna4cursor::CursorHw hw {};
            hw.cookie = &mmioCtx;
            hw.rdSeg2 = [](void *c, uint32_t seg2Off) -> uint32_t {
                const auto *ctx = static_cast<const CursorMmioCtx *>(c);
                return (ctx && ctx->drv) ? ctx->drv->mmioRead32(ctx->seg2 + seg2Off) : 0xFFFFFFFFu;
            };
            hw.wrSeg2 = [](void *c, uint32_t seg2Off, uint32_t val) -> bool {
                const auto *ctx = static_cast<const CursorMmioCtx *>(c);
                if (!ctx || !ctx->drv) return false;
                ctx->drv->mmioWrite32(ctx->seg2 + seg2Off, val);
                return true;
            };
            hw.delayUs = [](void *, uint32_t us) { IODelay(us); };
            hw.rdSeg3 = [](void *c, uint32_t seg3Off) -> uint32_t {
                const auto *ctx = static_cast<const CursorMmioCtx *>(c);
                return (ctx && ctx->drv) ? ctx->drv->mmioRead32(ctx->seg3 + seg3Off) : 0xFFFFFFFFu;
            };
            hw.wrSeg3 = [](void *c, uint32_t seg3Off, uint32_t val) -> bool {
                const auto *ctx = static_cast<const CursorMmioCtx *>(c);
                if (!ctx || !ctx->drv) return false;
                ctx->drv->mmioWrite32(ctx->seg3 + seg3Off, val);
                return true;
            };
            const uint32_t hubp = resolve_cursor_hubp(drv, dmuSeg2, pipe);
            if (hubp < rdna4cursor::kCursorMaxPipes) {
                const uint32_t partnerPipe = __atomic_load_n(&fPartnerPipe, __ATOMIC_ACQUIRE);
                const uint32_t partnerHubp = (partnerPipe < rdna4cursor::kCursorMaxPipes && partnerPipe != hubp)
                                                 ? partnerPipe
                                                 : UINT32_MAX;
                (void)rdna4cursor::disable_cursor_plane_pipes(hw, pipe, hubp, partnerHubp);
            }
        }
    }
    if (ownDrv) drv->release();
}

void AMDGarnetPrimaryFramebuffer::suspendCursorForDpms(GarnetDriver *driver) {
    if (!fCursorLock) return;
    IOLockLock(fCursorLock);
    // Do not overwrite pre-rotation saved visibility when DPMS blanks an already-rotated display.
    if (!fCursorDpmsSuspended &&
        __atomic_load_n(&fTransformAtomic, __ATOMIC_ACQUIRE) == rdna4fbprimary::kRotate0) {
        fDpmsSavedCursorVisible = fCursorVisible;
    }
    fCursorDpmsSuspended = true;
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
        disableCursorLocked(driver);
        fCursorNeedsProgram = true;
    }
    IOLockUnlock(fCursorLock);
}

void AMDGarnetPrimaryFramebuffer::clearCursorDpmsSuspended(bool invalidateVram) {
    if (!fCursorLock) return;
    IOLockLock(fCursorLock);
    const bool wasSuspended = fCursorDpmsSuspended;
    fCursorDpmsSuspended = false;
    const uint32_t transform = __atomic_load_n(&fTransformAtomic, __ATOMIC_ACQUIRE);
    const bool wantVisible = rdna4fbprimary::cursor_restore_visible_after_dpms(
        wasSuspended, fCursorVisible, fDpmsSavedCursorVisible);
    fCursorVisible = wantVisible && (transform == rdna4fbprimary::kRotate0);
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
        if (wasSuspended || invalidateVram) {
            fCursorNeedsProgram = true;
        }
        if (invalidateVram) {
            fCursorPackedTimingW = 0u;
            fCursorPackedTimingH = 0u;
            fCursorOdmVisMask = 0u;
        }
    }
    IOLockUnlock(fCursorLock);
}

void AMDGarnetPrimaryFramebuffer::restoreCursorAfterDpms(GarnetDriver *driver) {
    if (!fCursorLock) return;
    IOLockLock(fCursorLock);
    const bool wasSuspended = fCursorDpmsSuspended;
    fCursorDpmsSuspended = false;
    const bool wantVisible = rdna4fbprimary::cursor_restore_visible_after_dpms(
        wasSuspended, fCursorVisible, fDpmsSavedCursorVisible);
    const bool ready = (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u);
    const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t transform = __atomic_load_n(&fTransformAtomic, __ATOMIC_ACQUIRE);
    if (ready) {
        fCursorNeedsProgram = true;
    }
    if (rdna4fbprimary::cursor_hw_restore_allowed(ready, stopping, transform, /*dpmsSuspended=*/false)) {
        uint32_t timingW = 0u, timingH = 0u, scaledW = 0u, scaledH = 0u;
        loadActiveModeDims(&timingW, &timingH, &scaledW, &scaledH);
        bool uploaded = true;
        if (fCursorRawW > 0u && fCursorRawH > 0u && fCursorStage && fCursorPacked &&
            (timingW != fCursorPackedTimingW || timingH != fCursorPackedTimingH ||
             scaledW != fCursorPackedScaledW || scaledH != fCursorPackedScaledH)) {
            uploaded = packAndUploadCursorLocked(driver, timingW, timingH, scaledW, scaledH);
        }
        if (uploaded && wantVisible && fCursorW > 0u && fCursorH > 0u) {
            fCursorVisible = true;
            (void)programCursorHardwareLocked(/*moveOnly=*/false, /*visibilityChanged=*/true);
        } else {
            fCursorVisible = wantVisible;
        }
    } else {
        fCursorVisible = wantVisible && (transform == rdna4fbprimary::kRotate0);
    }
    IOLockUnlock(fCursorLock);
}

void AMDGarnetPrimaryFramebuffer::suspendCursorForRotation(GarnetDriver *driver) {
    if (!fCursorLock) return;
    IOLockLock(fCursorLock);
    if (fCursorVisible) {
        fDpmsSavedCursorVisible = true;
    }
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
        disableCursorLocked(driver);
        fCursorNeedsProgram = true;
    } else {
        fCursorVisible = false;
    }
    IOLockUnlock(fCursorLock);
}

void AMDGarnetPrimaryFramebuffer::restoreCursorAfterRotation(GarnetDriver *driver) {
    if (!fCursorLock) return;
    IOLockLock(fCursorLock);
    const bool ready = (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u);
    const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t transform = __atomic_load_n(&fTransformAtomic, __ATOMIC_ACQUIRE);
    const bool dpmsBlanked = fCursorDpmsSuspended ||
                             (__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u);
    if (ready) {
        fCursorNeedsProgram = true;
    }
    if (rdna4fbprimary::cursor_hw_restore_allowed(ready, stopping, transform, dpmsBlanked)) {
        uint32_t timingW = 0u, timingH = 0u, scaledW = 0u, scaledH = 0u;
        loadActiveModeDims(&timingW, &timingH, &scaledW, &scaledH);
        bool uploaded = true;
        if (fCursorRawW > 0u && fCursorRawH > 0u && fCursorStage && fCursorPacked &&
            (timingW != fCursorPackedTimingW || timingH != fCursorPackedTimingH ||
             scaledW != fCursorPackedScaledW || scaledH != fCursorPackedScaledH)) {
            uploaded = packAndUploadCursorLocked(driver, timingW, timingH, scaledW, scaledH);
        }
        if (uploaded && fDpmsSavedCursorVisible && fCursorW > 0u && fCursorH > 0u) {
            fCursorVisible = true;
            (void)programCursorHardwareLocked(/*moveOnly=*/false, /*visibilityChanged=*/true);
        }
    }
    IOLockUnlock(fCursorLock);
}

void AMDGarnetPrimaryFramebuffer::markCursorNeedsProgram() {
    if (!fCursorLock) return;
    IOLockLock(fCursorLock);
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
        fCursorNeedsProgram = true;
        // Force cursor VRAM re-upload on next reprogramCursorAfterModeset() so
        // post-D3cold wake restores cached host-RAM cursor pixels into wiped VRAM.
        fCursorPackedTimingW = 0u;
        fCursorPackedTimingH = 0u;
        fCursorOdmVisMask = 0u;
    }
    IOLockUnlock(fCursorLock);
}

bool AMDGarnetPrimaryFramebuffer::packAndUploadCursorLocked(GarnetDriver *driver,
                                                            uint32_t timingW, uint32_t timingH,
                                                            uint32_t scaledW, uint32_t scaledH) {
    uint32_t outW = fCursorRawW;
    uint32_t outH = fCursorRawH;
    uint32_t outHotX = fCursorRawHotX;
    uint32_t outHotY = fCursorRawHotY;
    rdna4cursor::scale_cursor_dims(
        fCursorRawW, fCursorRawH, fCursorRawHotX, fCursorRawHotY,
        scaledW, scaledH, timingW, timingH,
        &outW, &outH, &outHotX, &outHotY);

    // Premultiply ARGB alpha, resample to physical OTG cursor dimensions, and re-stride to DCN 64/128-px pitch.
    rdna4cursor::scale_and_pack_cursor_surface(
        fCursorStage, fCursorRawW, fCursorRawH, outW, outH, fCursorPacked);

    // Always upload into the slot NOT currently programmed in HUBP so repeated repacks
    // before program_cursor_plane() never clobber the live hardware scanout slot.
    const uint8_t nextSlot = rdna4cursor::cursor_next_slot(fCursorProgrammedSlot, fCursorSlotTotalBytes);
    const uint64_t slotOff = rdna4cursor::cursor_slot_byte_offset(nextSlot);
    bool uploaded = false;
    if (fCursorSlotMap && fCursorSlotMap->getVirtualAddress() &&
        fCursorSlotMap->getLength() >= slotOff + rdna4cursor::kCursorSlotBytes) {
        memcpy(reinterpret_cast<uint8_t *>(fCursorSlotMap->getVirtualAddress()) + slotOff,
               fCursorPacked, rdna4cursor::kCursorSlotBytes);
        amdgpu::storeFence();
        if (driver && driver->deviceContext()) {
            (void)amdgpu::gmc_hdp_flush(*driver->deviceContext());
        }
        uploaded = true;
    } else if (driver) {
        auto *dev = driver->deviceContext();
        auto *bc  = driver->bringupContext();
        if (dev && bc && fCursorVram.gpu_va >= bc->gmc.vram_start &&
            fCursorVram.size >= slotOff + rdna4cursor::kCursorSlotBytes) {
            const uint64_t off = (fCursorVram.gpu_va - bc->gmc.vram_start) + slotOff;
            if (amdgpu::bar0_range_ok(*dev, off, rdna4cursor::kCursorSlotBytes)) {
                amdgpu::bar0_memcpy_to_vram(*dev, off, fCursorPacked, rdna4cursor::kCursorSlotBytes);
                amdgpu::storeFence();
                (void)amdgpu::gmc_hdp_flush(*dev);
                uploaded = true;
            }
        }
    }

    if (!uploaded) {
        fCursorNeedsProgram = true;
        return false;
    }

    fCursorActiveSlot    = nextSlot;
    fCursorW             = outW;
    fCursorH             = outH;
    fCursorHotX          = outHotX;
    fCursorHotY          = outHotY;
    fCursorPackedTimingW = timingW;
    fCursorPackedTimingH = timingH;
    fCursorPackedScaledW = scaledW;
    fCursorPackedScaledH = scaledH;
    fCursorNeedsProgram  = true;
    return true;
}

bool AMDGarnetPrimaryFramebuffer::programCursorHardwareLocked(bool moveOnly, bool visibilityChanged) {
    if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u || fCursorMcAddr == 0ull) {
        return false;
    }
    if ((fCursorW == 0u || fCursorH == 0u) && (fCursorRawW == 0u || fCursorRawH == 0u)) {
        return true;
    }

    GarnetDriver *drv = retainOwnerDriver();
    if (!drv) return false;
    auto *dev = drv->deviceContext();
    if (!dev || !dev->rmmio) {
        drv->release();
        return false;
    }

    uint32_t timingW = 0u, timingH = 0u, scaledW = 0u, scaledH = 0u;
    loadActiveModeDims(&timingW, &timingH, &scaledW, &scaledH);
    if (fCursorRawW > 0u && fCursorRawH > 0u && fCursorStage && fCursorPacked &&
        (timingW != fCursorPackedTimingW || timingH != fCursorPackedTimingH ||
         scaledW != fCursorPackedScaledW || scaledH != fCursorPackedScaledH)) {
        if (!packAndUploadCursorLocked(drv, timingW, timingH, scaledW, scaledH)) {
            drv->release();
            return false;
        }
        moveOnly = false;
    }
    if (fCursorW == 0u || fCursorH == 0u) {
        drv->release();
        return true;
    }

    const uint32_t pipe = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
    const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
                                 ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
                                 : rdna4aux::kDefaultDmuSeg2Base;
    const uint32_t dmuSeg3 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 3)
                                 ? dev->ip.getBase(amdgpu::IPBlock::DMU, 3)
                                 : rdna4cursor::kDefaultDmuSeg3Base;

    bool ok = false;
    rdna4_display_fast_txn txn(false, getRegistryEntryID());
    if (txn.ok) {
        struct CursorMmioCtx {
            GarnetDriver *drv;
            uint32_t      seg2;
            uint32_t      seg3;
        } mmioCtx { drv, dmuSeg2, dmuSeg3 };

        rdna4cursor::CursorHw hw {};
        hw.cookie = &mmioCtx;
        hw.rdSeg2 = [](void *c, uint32_t seg2Off) -> uint32_t {
            const auto *ctx = static_cast<const CursorMmioCtx *>(c);
            return (ctx && ctx->drv) ? ctx->drv->mmioRead32(ctx->seg2 + seg2Off) : 0xFFFFFFFFu;
        };
        hw.wrSeg2 = [](void *c, uint32_t seg2Off, uint32_t val) -> bool {
            const auto *ctx = static_cast<const CursorMmioCtx *>(c);
            if (!ctx || !ctx->drv) return false;
            ctx->drv->mmioWrite32(ctx->seg2 + seg2Off, val);
            return true;
        };
        hw.delayUs = [](void *, uint32_t us) { IODelay(us); };
        hw.rdSeg3 = [](void *c, uint32_t seg3Off) -> uint32_t {
            const auto *ctx = static_cast<const CursorMmioCtx *>(c);
            return (ctx && ctx->drv) ? ctx->drv->mmioRead32(ctx->seg3 + seg3Off) : 0xFFFFFFFFu;
        };
        hw.wrSeg3 = [](void *c, uint32_t seg3Off, uint32_t val) -> bool {
            const auto *ctx = static_cast<const CursorMmioCtx *>(c);
            if (!ctx || !ctx->drv) return false;
            ctx->drv->mmioWrite32(ctx->seg3 + seg3Off, val);
            return true;
        };

        const uint32_t hubp = resolve_cursor_hubp(drv, dmuSeg2, pipe);
        if (hubp < rdna4cursor::kCursorMaxPipes) {
            int32_t physX = fCursorX;
            int32_t physY = fCursorY;
            rdna4cursor::scale_cursor_position(
                fCursorX, fCursorY,
                fCursorRawHotX, fCursorRawHotY,
                fCursorHotX, fCursorHotY,
                scaledW, scaledH, timingW, timingH,
                &physX, &physY);

            const uint32_t partnerPipe = __atomic_load_n(&fPartnerPipe, __ATOMIC_ACQUIRE);
            const bool odmDual = (partnerPipe < rdna4cursor::kCursorMaxPipes &&
                                  partnerPipe != hubp &&
                                  timingW >= 2u && (timingW & 1u) == 0u);

            rdna4cursor::CursorPlaneConfig cfg {};
            cfg.pipe         = pipe;
            cfg.hubp         = hubp;
            cfg.partnerHubp  = odmDual ? partnerPipe : UINT32_MAX;
            cfg.segmentWidth = odmDual ? (timingW / 2u) : 0u;
            cfg.rasterHeight = timingH;
            cfg.mcAddr       = rdna4cursor::cursor_slot_mc_addr(fCursorMcAddr, fCursorActiveSlot, fCursorSlotTotalBytes);
            cfg.width        = fCursorW;
            cfg.height       = fCursorH;
            cfg.x            = physX;
            cfg.y            = physY;
            // IOFramebuffer::setCursorState(x, y) passes hotspot-adjusted top-left coordinates in
            // scaled backing space; scale_cursor_position() maps the tip into physical OTG timing
            // space and subtracts the scaled hotspot (fCursorHotX/Y), so cfg.hotX/Y stay 0.
            cfg.hotX         = 0u;
            cfg.hotY         = 0u;
            cfg.pixClkKhz    = __atomic_load_n(&fActivePixClkKhz, __ATOMIC_ACQUIRE);
            cfg.enabled      = fCursorVisible;

            if (moveOnly && !fCursorNeedsProgram) {
                ok = rdna4cursor::move_cursor_plane(hw, cfg, visibilityChanged, &fCursorOdmVisMask);
            } else {
                amdgpu::storeFence();
                (void)amdgpu::gmc_hdp_flush(*dev);
                rdna4dcn::ScopedOtgUpdateLock otgLock(pipe, rdna4cursor::cursor_program_needs_otg_lock(hw, cfg));
                fCursorOdmVisMask = 0u;
                ok = rdna4cursor::program_cursor_plane(hw, cfg, &fCursorOdmVisMask);
                if (ok) {
                    fCursorProgrammedSlot = fCursorActiveSlot;
                    fCursorNeedsProgram = false;
                }
            }
        }
    }
    drv->release();
    return ok;
}

void AMDGarnetPrimaryFramebuffer::reprogramCursorAfterModeset() {
    if (!fCursorLock) return;
    GarnetDriver *drv = retainOwnerDriver();
    bool curVis = false;
    uint32_t curW = 0u, curH = 0u;
    IOLockLock(fCursorLock);
    const bool ready = (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u);
    const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t transform = __atomic_load_n(&fTransformAtomic, __ATOMIC_ACQUIRE);
    const bool dpmsBlanked = fCursorDpmsSuspended ||
                             (__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u);
    if (rdna4fbprimary::cursor_hw_restore_allowed(ready, stopping, transform, dpmsBlanked)) {
        uint32_t timingW = 0u, timingH = 0u, scaledW = 0u, scaledH = 0u;
        loadActiveModeDims(&timingW, &timingH, &scaledW, &scaledH);
        bool uploaded = true;
        if (fCursorRawW > 0u && fCursorRawH > 0u && fCursorStage && fCursorPacked &&
            (timingW != fCursorPackedTimingW || timingH != fCursorPackedTimingH ||
             scaledW != fCursorPackedScaledW || scaledH != fCursorPackedScaledH)) {
            uploaded = packAndUploadCursorLocked(drv, timingW, timingH, scaledW, scaledH);
        }
        if (uploaded && fCursorVisible && fCursorW > 0u && fCursorH > 0u) {
            fCursorNeedsProgram = true;
            (void)programCursorHardwareLocked(/*moveOnly=*/false, /*visibilityChanged=*/true);
            curVis = true;
            curW = fCursorW;
            curH = fCursorH;
        } else if (!fCursorVisible && fCursorNeedsProgram) {
            disableCursorLocked(drv, /*forceHw=*/true);
            fCursorNeedsProgram = false;
        }
    } else if (ready && !stopping && !dpmsBlanked &&
               transform != rdna4fbprimary::kRotate0 &&
               (fCursorVisible || fCursorNeedsProgram)) {
        disableCursorLocked(drv, /*forceHw=*/true);
        fCursorNeedsProgram = false;
    }
    IOLockUnlock(fCursorLock);
    if (curVis) {
        checkSubvpCursorEligibility(drv, curVis, curW, curH);
    }
    if (drv) drv->release();
}

void AMDGarnetPrimaryFramebuffer::flushDeferredCursorAfterWsaa() {
    if (!fCursorLock) return;
    bool needsProgram = false;
    IOLockLock(fCursorLock);
    needsProgram = fCursorNeedsProgram;
    IOLockUnlock(fCursorLock);
    if (needsProgram) {
        reprogramCursorAfterModeset();
    }
}

IOReturn AMDGarnetPrimaryFramebuffer::setCursorImage(void *cursorImage) {
    if (!fCursorLock ||
        __atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        return kIOReturnUnsupported;
    }
    if (__atomic_load_n(&fTransformAtomic, __ATOMIC_ACQUIRE) != rdna4fbprimary::kRotate0) {
        IOLockLock(fCursorLock);
        if (fCursorVisible) {
            if (wsaaDeferredAtomic()) {
                fCursorVisible = false;
            } else {
                disableCursorLocked(nullptr);
            }
            fCursorNeedsProgram = true;
        }
        IOLockUnlock(fCursorLock);
        return kIOReturnUnsupported;
    }

    GarnetDriver *drv = retainOwnerDriver();
    IOLockLock(fCursorLock);
    const bool ready = (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u);
    const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t transform = __atomic_load_n(&fTransformAtomic, __ATOMIC_ACQUIRE);
    const bool dpmsBlanked = fCursorDpmsSuspended ||
                             (__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u);
    const auto preAction = rdna4fbprimary::eval_cursor_request_action(
        ready, stopping, transform, dpmsBlanked);
    if (preAction == rdna4fbprimary::CursorRequestAction::RejectUnsupported ||
        !fCursorStage || !fCursorPacked) {
        if (transform != rdna4fbprimary::kRotate0 && fCursorVisible) {
            if (wsaaDeferredAtomic()) {
                fCursorVisible = false;
            } else {
                disableCursorLocked(drv);
            }
            fCursorNeedsProgram = true;
        }
        IOLockUnlock(fCursorLock);
        if (drv) drv->release();
        return kIOReturnUnsupported;
    }

    // cursorImage is an opaque (void *)(uintptr_t)frame index: frame 0 is both
    // the primary desktop cursor and IOFramebuffer::postOpen()'s capability probe.
    // Always forward it to convertCursorImage(), which validates the handle and
    // returns false during probing or for unsupported oversized cursors.
    // Zero staging buffer before convertCursorImage so trailing pixels stay transparent.
    bzero(fCursorStage, rdna4cursor::kCursorSlotBytes);

    IOHardwareCursorDescriptor desc {};
    bzero(&desc, sizeof(desc));
    desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
    desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
    desc.height       = rdna4cursor::kCursorMaxDim;
    desc.width        = rdna4cursor::kCursorMaxDim;
    desc.bitDepth     = kIO32ARGBPixelFormat;

    IOHardwareCursorInfo info {};
    bzero(&info, sizeof(info));
    info.majorVersion       = kHardwareCursorInfoMajorVersion;
    info.minorVersion       = kHardwareCursorInfoMinorVersion;
    info.hardwareCursorData = reinterpret_cast<UInt8 *>(fCursorStage);

    const bool conv = garnet_primary_fb_internal::fbParentConvertCursorImage(this, cursorImage, &desc, &info);
    if (!conv || info.cursorWidth == 0u || info.cursorHeight == 0u ||
        info.cursorWidth > rdna4cursor::kCursorMaxDim ||
        info.cursorHeight > rdna4cursor::kCursorMaxDim) {
        fCursorRawW          = 0u;
        fCursorRawH          = 0u;
        fCursorRawHotX       = 0u;
        fCursorRawHotY       = 0u;
        fCursorW             = 0u;
        fCursorH             = 0u;
        fCursorHotX          = 0u;
        fCursorHotY          = 0u;
        fCursorPackedTimingW = 0u;
        fCursorPackedTimingH = 0u;
        fCursorPackedScaledW = 0u;
        fCursorPackedScaledH = 0u;
        fDpmsSavedCursorVisible = false;
        if (wsaaDeferredAtomic()) {
            fCursorVisible = false;
            fCursorNeedsProgram = true;
        } else {
            disableCursorLocked(drv);
        }
        IOLockUnlock(fCursorLock);
        if (drv) drv->release();
        return kIOReturnUnsupported;
    }

    // Preserve raw unscaled ARGB in fCursorStage so mode transitions can re-scale cleanly.
    fCursorRawW    = info.cursorWidth;
    fCursorRawH    = info.cursorHeight;
    fCursorRawHotX = info.cursorHotSpotX;
    fCursorRawHotY = info.cursorHotSpotY;

    // Match Apple's native WSAA Defer semantics: stage the converted image but defer VRAM
    // upload and HW programming until the WSAA transaction exits Defer.
    if (wsaaDeferredAtomic()) {
        fCursorNeedsProgram  = true;
        fCursorPackedTimingW = 0u;
        fCursorPackedTimingH = 0u;
        fCursorPackedScaledW = 0u;
        fCursorPackedScaledH = 0u;
        fCursorOdmVisMask = 0u;
        IOLockUnlock(fCursorLock);
        if (drv) drv->release();
        return kIOReturnSuccess;
    }

    uint32_t timingW = 0u, timingH = 0u, scaledW = 0u, scaledH = 0u;
    loadActiveModeDims(&timingW, &timingH, &scaledW, &scaledH);
    const bool uploaded = packAndUploadCursorLocked(drv, timingW, timingH, scaledW, scaledH);
    if (!uploaded) {
        // Force a repack on the next attempt so a stale cached image isn't mistaken for the new one.
        fCursorPackedTimingW = 0u;
        fCursorPackedTimingH = 0u;
        fCursorPackedScaledW = 0u;
        fCursorPackedScaledH = 0u;
        fCursorOdmVisMask = 0u;
        IOLockUnlock(fCursorLock);
        if (drv) drv->release();
        return kIOReturnError;
    }

    const auto postAction = rdna4fbprimary::eval_cursor_request_action(
        __atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u,
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u,
        __atomic_load_n(&fTransformAtomic, __ATOMIC_ACQUIRE),
        fCursorDpmsSuspended || (__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u));
    if (postAction == rdna4fbprimary::CursorRequestAction::RejectUnsupported) {
        if (fCursorVisible) {
            if (wsaaDeferredAtomic()) {
                fCursorVisible = false;
            } else {
                disableCursorLocked(drv);
            }
            fCursorNeedsProgram = true;
        }
        IOLockUnlock(fCursorLock);
        if (drv) drv->release();
        return kIOReturnUnsupported;
    }

    bool ok = true;
    const bool hwActive = (postAction == rdna4fbprimary::CursorRequestAction::ProgramHardware);
    if (fCursorVisible && hwActive) {
        ok = programCursorHardwareLocked(/*moveOnly=*/false, /*visibilityChanged=*/false);
    }

    const bool curVis = fCursorVisible && hwActive;
    const uint32_t curW = fCursorW;
    const uint32_t curH = fCursorH;
    IOLockUnlock(fCursorLock);

    checkSubvpCursorEligibility(drv, curVis, curW, curH);
    if (drv) drv->release();
    return ok ? kIOReturnSuccess : kIOReturnError;
}

IOReturn AMDGarnetPrimaryFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible) {
    if (!fCursorLock ||
        __atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        return kIOReturnUnsupported;
    }

    IOLockLock(fCursorLock);
    const bool ready = (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u);
    const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t transform = __atomic_load_n(&fTransformAtomic, __ATOMIC_ACQUIRE);
    const bool dpmsBlanked = fCursorDpmsSuspended ||
                             (__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u);
    const auto action = rdna4fbprimary::eval_cursor_request_action(
        ready, stopping, transform, dpmsBlanked);
    if (action == rdna4fbprimary::CursorRequestAction::RejectUnsupported) {
        if (transform != rdna4fbprimary::kRotate0 && fCursorVisible) {
            if (wsaaDeferredAtomic()) {
                fCursorVisible = false;
            } else {
                disableCursorLocked(nullptr);
            }
            fCursorNeedsProgram = true;
        }
        IOLockUnlock(fCursorLock);
        return kIOReturnUnsupported;
    }

    const bool visibilityChanged = (visible != fCursorVisible);
    const bool posChanged = (x != fCursorX || y != fCursorY);
    fCursorX = x;
    fCursorY = y;

    if (action == rdna4fbprimary::CursorRequestAction::DeferDpmsBlanked) {
        fDpmsSavedCursorVisible = visible;
        fCursorNeedsProgram = true;
        IOLockUnlock(fCursorLock);
        return kIOReturnSuccess;
    }

    fCursorVisible = visible;
    fDpmsSavedCursorVisible = visible;
    if (wsaaDeferredAtomic()) {
        fCursorNeedsProgram = true;
        IOLockUnlock(fCursorLock);
        return kIOReturnSuccess;
    }
    if (((fCursorW == 0u || fCursorH == 0u) && (fCursorRawW == 0u || fCursorRawH == 0u)) ||
        (!visibilityChanged && !fCursorNeedsProgram && (!visible || !posChanged))) {
        IOLockUnlock(fCursorLock);
        return kIOReturnSuccess;
    }

    const uint32_t prevW = fCursorW;
    const uint32_t prevH = fCursorH;
    // Use lightweight move_cursor_plane on pointer motion; full program only when image/mode changed.
    const bool ok = programCursorHardwareLocked(/*moveOnly=*/!fCursorNeedsProgram, visibilityChanged);
    const bool curVis = fCursorVisible;
    const uint32_t curW = fCursorW;
    const uint32_t curH = fCursorH;
    const bool dimsChanged = (curW != prevW || curH != prevH);
    IOLockUnlock(fCursorLock);

    if (visibilityChanged || dimsChanged) {
        GarnetDriver *drv = retainOwnerDriver();
        checkSubvpCursorEligibility(drv, curVis, curW, curH);
        if (drv) drv->release();
    }
    return ok ? kIOReturnSuccess : kIOReturnError;
}
