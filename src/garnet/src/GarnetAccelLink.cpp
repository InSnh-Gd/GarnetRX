// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetAccelLink.cpp: GarnetMetalOps ABI 8 table (280 bytes) connecting
// Garnet.kext to GarnetAccel.kext (IOAccelerator2), live IOAccelDisplayPipe
// hooks & birth-arming pre_register, structured AppleGVA IORegistry publishing,
// ABI 5/6/7 telemetry hooks, IOAccelSubmitter2 delegation, and ABI 8 restart,
// allocation accounting, purgeable, triage/VRR, and lifecycle hooks.

#include "GarnetAccelLink.hpp"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "GarnetBootSequencer.hpp"
#include "GarnetDriver.hpp"
#include "GarnetDriverInternal.hpp"
#include "GarnetNativeABI.h"
#include "GarnetNativeClient.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "GarnetUserClientABI.h"
#include "GarnetUserspaceABI.h"
#include "garnet_version.h"
#include "amd/amdgpu_asic.h"
#include "amd/amdgpu_log.h"
#include "amd/garnet_ioaccel_res.hpp"
#include "amd/garnet_submit_internal.hpp"
#include "amd/garnet_telemetry.hpp"
#include "amd/garnet_vcn_device.h"
#include "amd/native_disp.h"
#include "amd/native_disp_pure.h"
#include "amd/native_metal_pure.h"
#include "amd/native_open_policy_pure.h"
#include "amd/native_s1c.h"

#define MNLOG(fmt, ...) AMDGPU_LOG("metal", fmt, ##__VA_ARGS__)

#ifndef GARNET_BUILD_UUID_STR
#define GARNET_BUILD_UUID_STR "00000000000000000000000000000000"
#endif

static_assert(GARNET_METAL_UC_GARNETN == RDNA4N_UC_TYPE,
              "GarnetMetalOps.h and GarnetNativeABI.h 'GRNT' user-client type must match");
static_assert(garnet_uabi::kGarnetUabiExpectedUc == RDNA4_UC_ABI_VERSION,
              "GarnetUserspaceABI.h ucAbi constant must match GarnetUserClientABI.h");
static_assert(garnet_uabi::kGarnetUabiNativeMajor == GARNET_NATIVE_ABI_VERSION,
              "GarnetUserspaceABI.h nativeMajor constant must match GarnetNativeABI.h");
static_assert(garnet_uabi::kGarnetUabiNativeMinor == GARNET_NATIVE_ABI_MINOR,
              "GarnetUserspaceABI.h nativeMinor constant must match GarnetNativeABI.h");

uint32_t garnetmetal_factory_mask_now(void) {
    uint32_t val = 0u;
    const bool present = PE_parse_boot_argn("garnet-metal-fact", &val, sizeof(val));
    return rdna4disp::fact_mask(rdna4disp_latched_on(),
                                garnetmetal::factory_mask(present, val),
                                rdna4disp_fact_bits());
}

namespace {

struct Dev {
    uint32_t                    magic;
    IOBufferMemoryDescriptor   *md;
    amdgpu::GarnetDmaMapping    stampDma;
    volatile uint32_t          *va;
    void                       *accel; // identity only (not retained)
};

constexpr uint32_t kDevMagic = 0x4D44564Eu;

IOLock                *gLinkLock   { nullptr };
GarnetDriver          *gOwner      { nullptr }; // borrowed until shutdown; retained locally across pre_register/open
IOService             *gAccel      { nullptr }; // retained from pre_register until unlink/shutdown
volatile uint32_t      gLinked     { 0u };
volatile uint32_t      gReadyNo    { 0u };
volatile uint32_t      gAuxTraceLogLatch { 0u }; // 0=unset, 1=off, 2=on (opt-in garnet-aux-trace=1)
volatile uint32_t      gAccelSuspended   { 0u };
volatile uint64_t      gAccelSleepEpoch  { 0ull };
volatile uint64_t      gAccelWakeEpoch   { 0ull };

bool aux_trace_log_enabled() {
    uint32_t v = __atomic_load_n(&gAuxTraceLogLatch, __ATOMIC_ACQUIRE);
    if (v == 0u) {
        uint32_t arg = 0u;
        const bool on = PE_parse_boot_argn("garnet-aux-trace", &arg, sizeof(arg)) && arg != 0u;
        v = on ? 2u : 1u;
        __atomic_store_n(&gAuxTraceLogLatch, v, __ATOMIC_RELEASE);
    }
    return v == 2u;
}

// Static singleton storage so concurrent lock-free readers never observe freed memory.
Dev                    gStaticDev {};
Dev                   *gDev        { nullptr };
garnetmetal::VhookCounts gVhookCounts {};

// Static lifetime required because IOAccelConfig+0x00 stores this raw C-string pointer.
const char kAccelName[] = "Garnet Accelerator";

uint64_t now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

void ensure_link_lock() {
    if (__atomic_load_n(&gLinkLock, __ATOMIC_ACQUIRE)) return;
    IOLock *l = IOLockAlloc();
    if (l && !OSCompareAndSwapPtr(nullptr, l, &gLinkLock)) {
        IOLockFree(l);
    }
}

void publish_gva_properties(IOService *accel) {
    if (!accel) return;
    uint32_t arg = 1u;
    const bool present = PE_parse_boot_argn("garnet-gva", &arg, sizeof(arg));
    const bool bootOn = garnetmetal::gva_boot_enabled(present, arg);

    auto &ctx = garnet_bringup_ctx();
    if (!garnetmetal::gva_publish_enabled(bootOn, amdgpu::vcn5::submit_mask(ctx),
                                          amdgpu::vcn5::vt_enabled(), amdgpu::n1c_hung())) {
        return;
    }

    accel->setProperty("IODVDBundleName", "GarnetVADriver");
    accel->setProperty("IOVARendererID", static_cast<uint64_t>(garnetmetal::kGvaRendererId), 32);
    accel->setProperty("IOVARendererSubID", static_cast<uint64_t>(garnetmetal::kGvaRendererSubId), 32);
    accel->setProperty("IOGVACodec", "AMDVCN2");
    accel->setProperty("IOGVAHEVCDecode", "1");
    accel->setProperty("IOGVAHEVCEncode", "1");

    // IOGVAHEVCDecodeCapabilities: profiles [1, 2, 3], VTMaxDecodeLevel = 186 (Level 6.2).
    if (OSDictionary *decCap = OSDictionary::withCapacity(2)) {
        if (OSArray *profs = OSArray::withCapacity(3)) {
            for (uint32_t p = 1u; p <= 3u; ++p) {
                if (OSNumber *n = OSNumber::withNumber(p, 32)) {
                    profs->setObject(n);
                    n->release();
                }
            }
            decCap->setObject("VTSupportedProfileArray", profs);
            profs->release();
        }
        if (OSDictionary *perProf = OSDictionary::withCapacity(3)) {
            const char *pKeys[3] = { "1", "2", "3" };
            for (unsigned i = 0u; i < 3u; ++i) {
                if (OSDictionary *d = OSDictionary::withCapacity(1)) {
                    if (OSNumber *lvl = OSNumber::withNumber(garnetmetal::kGvaHevcMaxDecodeLevel, 32)) {
                        d->setObject("VTMaxDecodeLevel", lvl);
                        lvl->release();
                    }
                    perProf->setObject(pKeys[i], d);
                    d->release();
                }
            }
            decCap->setObject("VTPerProfileDetails", perProf);
            perProf->release();
        }
        accel->setProperty("IOGVAHEVCDecodeCapabilities", decCap);
        decCap->release();
    }

    // IOGVAHEVCEncodeCapabilities: profiles [1, 2], VTPerProfileDetails -> VTMaxEncodeLevel = 183, Q=50, R=350.
    if (OSDictionary *encCap = OSDictionary::withCapacity(4)) {
        if (OSArray *profs = OSArray::withCapacity(2)) {
            for (uint32_t p = 1u; p <= 2u; ++p) {
                if (OSNumber *n = OSNumber::withNumber(p, 32)) {
                    profs->setObject(n);
                    n->release();
                }
            }
            encCap->setObject("VTSupportedProfileArray", profs);
            profs->release();
        }
        if (OSDictionary *perProf = OSDictionary::withCapacity(2)) {
            const char *pKeys[2] = { "1", "2" };
            for (unsigned i = 0u; i < 2u; ++i) {
                if (OSDictionary *d = OSDictionary::withCapacity(1)) {
                    if (OSNumber *lvl = OSNumber::withNumber(garnetmetal::kGvaHevcMaxEncodeLevel, 32)) {
                        d->setObject("VTMaxEncodeLevel", lvl);
                        lvl->release();
                    }
                    perProf->setObject(pKeys[i], d);
                    d->release();
                }
            }
            encCap->setObject("VTPerProfileDetails", perProf);
            perProf->release();
        }
        if (OSNumber *q = OSNumber::withNumber(garnetmetal::kGvaEncodeQualityRating, 32)) {
            encCap->setObject("VTQualityRating", q);
            q->release();
        }
        if (OSNumber *r = OSNumber::withNumber(garnetmetal::kGvaEncodeVtRating, 32)) {
            encCap->setObject("VTRating", r);
            r->release();
        }
        accel->setProperty("IOGVAHEVCEncodeCapabilities", encCap);
        encCap->release();
    }

    // IOGVAH264EncodeCapabilities: Q=50, R=350.
    if (OSDictionary *h264Cap = OSDictionary::withCapacity(2)) {
        if (OSNumber *q = OSNumber::withNumber(garnetmetal::kGvaEncodeQualityRating, 32)) {
            h264Cap->setObject("VTQualityRating", q);
            q->release();
        }
        if (OSNumber *r = OSNumber::withNumber(garnetmetal::kGvaEncodeVtRating, 32)) {
            h264Cap->setObject("VTRating", r);
            r->release();
        }
        accel->setProperty("IOGVAH264EncodeCapabilities", h264Cap);
        h264Cap->release();
    }
}

bool publish_accel_properties(GarnetDriver *owner, IOService *accel) {
    if (!owner || !accel) return false;

    const amdgpu::AsicInfo *asic = amdgpu::asic_current();
    const amdgpu::BringupContext &bctx = garnet_bringup_ctx();
    const uint16_t pciDev = bctx.dev ? bctx.dev->pciDeviceId : 0u;
    const uint8_t  pciRev = bctx.dev ? bctx.dev->pciRevId : 0xFFu;
    const char *cardName = asic ? amdgpu::asic_pci_name_rev(asic, pciDev, pciRev) : nullptr;
    char modelBuf[64] {};
    if (cardName && strncmp(cardName, "AMD", 3) != 0) {
        snprintf(modelBuf, sizeof(modelBuf), "AMD Radeon %s", cardName);
    } else {
        strlcpy(modelBuf, cardName ? cardName : "AMD Radeon RX 9000 Series", sizeof(modelBuf));
    }

    OSData *modelData = OSData::withBytes(modelBuf, static_cast<unsigned int>(strlen(modelBuf) + 1u));
    const rdna4disp::OpsShape shape = rdna4disp::ops_shape(rdna4disp_latched_on());
    const uint32_t readyVal = garnetmetal::ready_at_publish(
        __atomic_load_n(&gReadyNo, __ATOMIC_ACQUIRE) != 0u, amdgpu::n1c_hung());

    // Derive immutable "Garnet,MemoryCaps" (snake_case schema v1 matching GarnetMetal.bundle)
    // and "Garnet,MaxBufferLength" from probed VRAM/BAR0 pools.
    const uint64_t visPool = bctx.gmc.vram_alloc.is_inited() ? bctx.gmc.vram_alloc.size() : 0ull;
    const uint64_t hiPool  = bctx.gmc.vram_alloc_hi.is_inited() ? bctx.gmc.vram_alloc_hi.size() : 0ull;
    const rdna4native::s1c::MemoryCapsSnap mc = rdna4native::s1c::derive_memory_caps(
        bctx.gmc.real_vram_size, visPool, hiPool,
        bctx.gmc.visible_vram_size,
        amdgpu::app_vram_cap_bytes_for(visPool, hiPool,
                                       bctx.gmc.visible_vram_size,
                                       bctx.gmc.real_vram_size));
    const uint64_t maxBufLen = mc.valid ? mc.compositeMaxBuffer : garnetmetal::kMaxSingleBuffer;

    bool ok = modelData != nullptr &&
              accel->setProperty("model", modelData) &&
              accel->setProperty("MetalPluginName", "GarnetMetal") &&
              accel->setProperty("MetalPluginClassName", "GarnetDevice") &&
              accel->setProperty("Garnet,MetalABI", static_cast<uint64_t>(shape.abi), 32) &&
              accel->setProperty("Garnet,TaskVASize", static_cast<uint64_t>(garnetmetal::kTaskVaSize), 64) &&
              accel->setProperty("Garnet,VRAMBytes", static_cast<uint64_t>(bctx.gmc.real_vram_size), 64) &&
              accel->setProperty("Garnet,MaxBufferLength", maxBufLen, 64) &&
              accel->setProperty("Garnet,KextBuild", static_cast<uint64_t>(GARNET_KEXT_BUILD), 32) &&
              accel->setProperty("Garnet,Ready", static_cast<uint64_t>(readyVal), 32);
    if (modelData) modelData->release();

    if (ok && mc.valid) {
        if (OSDictionary *capsDict = OSDictionary::withCapacity(7u)) {
            const char *keys[7] = {
                "version", "physical", "pool", "visible",
                "application_budget", "max_buffer", "composite_max_buffer"
            };
            const uint64_t vals[7] = {
                mc.version, mc.physical, mc.pool, mc.visible,
                mc.applicationBudget, mc.maxBuffer, mc.compositeMaxBuffer
            };
            bool capsOk = true;
            for (unsigned i = 0u; capsOk && i < 7u; ++i) {
                OSNumber *num = OSNumber::withNumber(vals[i], 64u);
                capsOk = num && capsDict->setObject(keys[i], num);
                if (num) num->release();
            }
            if (capsOk) {
                ok = accel->setProperty("Garnet,MemoryCaps", capsDict);
            } else {
                ok = false;
            }
            capsDict->release();
        } else {
            ok = false;
        }
    }

    if (ok) {
        publish_gva_properties(accel);
    }
    return ok;
}

void *op_device_open(void *accel, void *provider) {
    if (!provider || !accel || amdgpu::n1c_hung() || !garnet_boot_linking()) return nullptr;
    if (__atomic_load_n(&gDev, __ATOMIC_ACQUIRE) != nullptr) return nullptr;
    if (provider != garnet_driver_pci()) return nullptr;
    ensure_link_lock();
    if (!gLinkLock) return nullptr;

    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
        garnetmetal::kStampBytes,
        static_cast<mach_vm_address_t>(garnetmetal::kStampPhysMask));
    if (!md) {
        MNLOG("device_open: stamp page allocation failed");
        return nullptr;
    }
    if (md->prepare() != kIOReturnSuccess) {
        md->release();
        return nullptr;
    }
    amdgpu::GarnetDmaMapping stampDma {};
    const kern_return_t dmaKr = stampDma.mapContiguous(
        md, garnetmetal::kStampBytes, 4096ull, garnet_dma::kGpuDmaAddressBits);
    const uint64_t stampIova = stampDma.contiguousIova;
    void *cpu = md->getBytesNoCopy();
    if (dmaKr != kIOReturnSuccess || !stampDma.valid() || !cpu ||
        !garnetmetal::stamp_page_ok(stampIova, stampDma.mappedBytes,
                                    static_cast<uint64_t>(md->getLength()))) {
        MNLOG("device_open: stamp page unusable (kr=%#x iova %#llx len %llu)",
              (unsigned)dmaKr, (unsigned long long)stampIova,
              (unsigned long long)md->getLength());
        stampDma.release();
        md->complete();
        md->release();
        return nullptr;
    }
    bzero(cpu, garnetmetal::kStampBytes);

    IOLockLock(gLinkLock);
    if (__atomic_load_n(&gDev, __ATOMIC_ACQUIRE) != nullptr || !garnet_boot_linking()) {
        IOLockUnlock(gLinkLock);
        stampDma.release();
        md->complete();
        md->release();
        return nullptr;
    }
    Dev *d = &gStaticDev;
    d->md = md;
    d->stampDma = stampDma;
    d->va = static_cast<volatile uint32_t *>(cpu);
    d->accel = accel;
    __atomic_store_n(&d->magic, kDevMagic, __ATOMIC_RELEASE);
    __atomic_store_n(&gDev, d, __ATOMIC_RELEASE);
    IOLockUnlock(gLinkLock);
    MNLOG("device_open: stamp page iova %#llx kva %p (iommu=%u)",
          (unsigned long long)stampIova, cpu, stampDma.iommuMapped ? 1u : 0u);
    return d;
}

void op_device_close(void *ctx) {
    Dev *d = static_cast<Dev *>(ctx);
    if (!d || d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) || d->magic != kDevMagic) return;
    ensure_link_lock();
    IOService *acc = nullptr;
    IOBufferMemoryDescriptor *md = nullptr;
    amdgpu::GarnetDmaMapping stampDma {};
    if (gLinkLock) {
        IOLockLock(gLinkLock);
        if (d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) || d->magic != kDevMagic) {
            IOLockUnlock(gLinkLock);
            return;
        }
        __atomic_store_n(&gDev, static_cast<Dev *>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&gLinked, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&d->magic, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&d->accel, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&d->va, static_cast<volatile uint32_t *>(nullptr), __ATOMIC_RELEASE);
        md = d->md;
        d->md = nullptr;
        stampDma = d->stampDma;
        d->stampDma = amdgpu::GarnetDmaMapping {};
        acc = gAccel;
        gAccel = nullptr;
        IOLockUnlock(gLinkLock);
    } else {
        __atomic_store_n(&gDev, static_cast<Dev *>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&gLinked, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&d->magic, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&d->accel, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&d->va, static_cast<volatile uint32_t *>(nullptr), __ATOMIC_RELEASE);
        md = d->md;
        d->md = nullptr;
        stampDma = d->stampDma;
        d->stampDma = amdgpu::GarnetDmaMapping {};
    }
    amdgpu::n1c_set_gpu_restart_callback(nullptr, nullptr);
    rdna4disp_on_unlink();
    if (acc) acc->release();
    stampDma.release(amdgpu::n1c_hung());
    if (md) {
        if (!amdgpu::n1c_hung()) {
            md->complete();
            md->release();
        }
    }
    MNLOG("device_close");
}

int op_populate_config(uint8_t *cfg, uint32_t bytes) {
    const amdgpu::BringupContext &bctx = garnet_bringup_ctx();
    const uint64_t realVram = bctx.gmc.real_vram_size;
    uint32_t alignArg = 0u;
    const bool alignPresent = PE_parse_boot_argn("garnet-ioaccel-align-mask", &alignArg, sizeof(alignArg));
    const uint32_t alignMask = garnetmetal::resolve_ioaccel_align_mask(alignPresent, alignArg);
    const int rc = garnetmetal::config_populate(
        cfg, bytes, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(kAccelName)),
        realVram, alignMask);
    if (rc != 0) {
        MNLOG("populate_config: refused rc %d", rc);
    } else if (alignPresent) {
        MNLOG("populate_config: garnet-ioaccel-align-mask=%u -> effective=%u",
              alignArg, alignMask);
    }
    return rc;
}

void *op_stamp_memory(void *ctx, uint32_t *n) {
    if (n) *n = 0u;
    Dev *d = static_cast<Dev *>(ctx);
    if (!d || !gLinkLock) return nullptr;
    IOLockLock(gLinkLock);
    void *md = (d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic)
                   ? static_cast<void *>(d->md)
                   : nullptr;
    IOLockUnlock(gLinkLock);
    return md;
}

volatile uint32_t *op_stamp_va(void *ctx) {
    Dev *d = static_cast<Dev *>(ctx);
    if (!d || !gLinkLock) return nullptr;
    IOLockLock(gLinkLock);
    volatile uint32_t *va = (d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic)
                                ? d->va
                                : nullptr;
    IOLockUnlock(gLinkLock);
    return va;
}

int op_task_window(void *, uint32_t kind, uint64_t *size, uint64_t *reserve) {
    return garnetmetal::task_window(kind, size, reserve);
}

uint32_t op_factory_mask(void *) {
    return garnetmetal_factory_mask_now();
}

int op_mm_hook(void *, uint32_t op, void *obj) {
    return amdgpu::ioaccel_res::handle_mm_hook(op, obj);
}

void op_trace(uint32_t event, uint64_t a, uint64_t b) {
    if (aux_trace_log_enabled()) {
        MNLOG("aux trace: event %u a %#llx b %#llx",
              (unsigned)event, (unsigned long long)a, (unsigned long long)b);
    }
    rdna4disp_on_trace(event, a, b);
    if (event == GARNET_TR_STARTED) {
        garnet_boot_on_accel_started(a != 0ull);
    }
}

int op_vhook(void *ctx, uint32_t cls, uint32_t slot, void *self, const uint64_t *args,
             uint32_t nargs, uint64_t *ret) {
    ensure_link_lock();
    uint32_t count = 0u;
    if (gLinkLock) {
        IOLockLock(gLinkLock);
        count = garnetmetal::vhook_count(gVhookCounts, cls, slot);
        IOLockUnlock(gLinkLock);
    }
    int handled = 0;
    if (cls == GARNET_VC_RESOURCE || cls == GARNET_VC_VIDMEMORY) {
        handled = amdgpu::ioaccel_res::handle_vhook(cls, slot, self, args, nargs, ret);
    }
    if (!handled && cls == GARNET_VC_RESOURCE && slot == 62u) {
        handled = rdna4disp_res62(self, args, nargs, ret);
    }
    if (!handled) {
        uint32_t mask = 0u;
        if (cls == GARNET_VC_VIDMEMORY || cls == GARNET_VC_RESOURCE) {
            mask = op_factory_mask(ctx);
        }
        handled = garnetmetal::vhook_handle(mask, cls, slot, args, nargs, ret,
                                            garnetmetal::kKernelMin);
    }
    const uint32_t lk = garnetmetal::vhook_log_kind(count);
    if (lk == garnetmetal::kVhLogFull) {
        MNLOG("vhook cls=%u slot=%u nargs=%u handled=%d count=%u",
              cls, slot, nargs, handled, count);
    } else if (lk == garnetmetal::kVhLogCount) {
        MNLOG("vhook cls=%u slot=%u count=%u", cls, slot, count);
    }
    return handled;
}

int op_disp_hook(void *ctx, uint32_t cls, uint32_t slot, void *self,
                 const uint64_t *args, uint32_t nargs, uint64_t *ret) {
    return rdna4disp_hook(ctx, cls, slot, self, args, nargs, ret);
}

void *op_pci_device(void *ctx) {
    return rdna4disp_pci_device(ctx);
}

// Lock order: drop gLinkLock before create() (create takes client lock; hung_latched takes gLinkLock under it).
int32_t op_native_open(void *ctx, void *accel, void *task, void *securityId, uint32_t type, void **handler) {
    if (!handler) return static_cast<int32_t>(kIOReturnBadArgument);
    Dev *d = static_cast<Dev *>(ctx);
    bool live = false, isAccel = false, linkLive = false;
    GarnetDriver *owner = nullptr;
    if (gLinkLock) {
        IOLockLock(gLinkLock);
        live = d != nullptr && d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic;
        isAccel = live && accel != nullptr && accel == d->accel;
        linkLive = __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) != 0u;
        owner = gOwner;
        if (owner) owner->retain();
        IOLockUnlock(gLinkLock);
    }
    const uint32_t v = garnetmetal::native_open_verdict(
        type == GARNET_METAL_UC_GARNETN, live, isAccel, linkLive && owner != nullptr);
    if (v != garnetmetal::kOk) {
        if (owner) owner->release();
        return static_cast<int32_t>(v);
    }
    IOAccelGarnetNativeClient *nc = IOAccelGarnetNativeClient::create(
        static_cast<IOService *>(accel),
        static_cast<task_t>(task),
        securityId,
        type,
        rdna4native::policy::kRouteAccelerator);
    owner->release();
    if (!nc) return static_cast<int32_t>(kIOReturnNotPrivileged);
    *handler = nc;
    return static_cast<int32_t>(kIOReturnSuccess);
}

// Called by GarnetAccelerator::start after IOGraphicsAccelerator2::start and BEFORE registerService().
// Non-zero causes the aux kext to unwind family start and never register the accelerator.
int32_t op_pre_register(void *ctx, void *accelVoid) {
    Dev *d = static_cast<Dev *>(ctx);
    ensure_link_lock();
    GarnetDriver *owner = nullptr;
    bool live = false;
    if (gLinkLock) {
        IOLockLock(gLinkLock);
        live = d != nullptr && d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) &&
               d->magic == kDevMagic && accelVoid != nullptr && accelVoid == d->accel;
        owner = live ? gOwner : nullptr;
        if (owner) owner->retain();
        IOLockUnlock(gLinkLock);
    }
    if (!live || !owner || amdgpu::n1c_hung()) {
        if (owner) owner->release();
        return static_cast<int32_t>(amdgpu::n1c_hung() ? kIOReturnAborted : kIOReturnNotReady);
    }
    if (!garnet_boot_linking()) {
        garnet_boot_note_pre_register(garnetboot::Reason::HoldTimeout, 0ull, 0u);
        owner->release();
        return static_cast<int32_t>(kIOReturnNotReady);
    }

    IOService *accel = static_cast<IOService *>(accelVoid);
    if (!publish_accel_properties(owner, accel)) {
        owner->release();
        return static_cast<int32_t>(kIOReturnNoMemory);
    }

    // Retain gAccel before birth-arm so accelerator property writes work during adopt/arm.
    accel->retain();
    IOLockLock(gLinkLock);
    IOService *prev = gAccel;
    gAccel = accel;
    IOLockUnlock(gLinkLock);
    if (prev) prev->release();

    if (garnet_boot_display_active(owner)) {
        const uint64_t tArm = now_ns();
        uint64_t birthOut[13] {};
        uint32_t failStep = 0u;
        uint32_t pipes = 0u;
        const uint32_t st = rdna4disp_birth_arm(accel, birthOut, &failStep, &pipes);
        const uint64_t curNs = now_ns();
        const uint64_t msArm = curNs >= tArm ? (curNs - tArm) / 1000000ull : 0ull;
        if (st != rdna4disp::kOk || !garnet_boot_linking()) {
            const garnetboot::Reason why = !garnet_boot_linking()
                                               ? garnetboot::Reason::HoldTimeout
                                               : (failStep == 1u ? garnetboot::Reason::Adopt
                                                                 : garnetboot::Reason::Arm);
            garnet_boot_note_pre_register(why, msArm, pipes);
            IOLockLock(gLinkLock);
            IOService *drop = gAccel;
            gAccel = nullptr;
            IOLockUnlock(gLinkLock);
            rdna4disp_on_unlink();
            if (drop) drop->release();
            owner->release();
            MNLOG("pre_register: birth-arm refused (status %u, failStep %u, linking %d)",
                  (unsigned)st, (unsigned)failStep, (int)garnet_boot_linking());
            return static_cast<int32_t>(kIOReturnNotReady);
        }
        accel->setProperty("Garnet,DisplayActive", kOSBooleanTrue);
        __atomic_store_n(&gLinked, 1u, __ATOMIC_RELEASE);
        garnet_boot_note_pre_register(garnetboot::Reason::None, msArm, pipes);
    } else {
        if (!garnet_boot_linking()) {
            garnet_boot_note_pre_register(garnetboot::Reason::HoldTimeout, 0ull, 0u);
            IOLockLock(gLinkLock);
            IOService *drop = gAccel;
            gAccel = nullptr;
            IOLockUnlock(gLinkLock);
            if (drop) drop->release();
            owner->release();
            return static_cast<int32_t>(kIOReturnNotReady);
        }
        accel->setProperty("Garnet,DisplayActive", kOSBooleanFalse);
        __atomic_store_n(&gLinked, 1u, __ATOMIC_RELEASE);
        garnet_boot_note_pre_register(garnetboot::Reason::None, 0ull, 0u);
    }

    owner->release();
    return static_cast<int32_t>(kIOReturnSuccess);
}

int32_t op_get_telemetry(void *ctx, int32_t *tempC, uint32_t *fanRpm, uint32_t *validMask) {
    if (!tempC || !fanRpm || !validMask) return static_cast<int32_t>(kIOReturnBadArgument);
    *tempC = 0;
    *fanRpm = 0u;
    *validMask = 0u;
    Dev *d = static_cast<Dev *>(ctx);
    if (!d || !gLinkLock) return static_cast<int32_t>(kIOReturnNotReady);
    if (!IOLockTryLock(gLinkLock)) return static_cast<int32_t>(kIOReturnBusy);
    const bool live = d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic &&
                      __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) != 0u;
    GarnetDriver *owner = live ? gOwner : nullptr;
    if (owner) owner->retain();
    IOLockUnlock(gLinkLock);
    if (!owner) return static_cast<int32_t>(kIOReturnNotReady);
    const int32_t rc = owner->readThermalTelemetry(tempC, fanRpm, validMask);
    owner->release();
    return rc;
}

int32_t op_get_telemetry_v2(void *ctx, struct GarnetTelemetryV2 *out) {
    if (!out) return static_cast<int32_t>(kIOReturnBadArgument);
    Dev *d = static_cast<Dev *>(ctx);
    if (!d || d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&d->magic, __ATOMIC_ACQUIRE) != kDevMagic ||
        __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) == 0u) {
        *out = GarnetTelemetryV2 {};
        return static_cast<int32_t>(kIOReturnNotReady);
    }
    return amdgpu::telemetry_v2_read(out);
}

int32_t op_get_client_gpu_time(void *, void *token, uint64_t *lastSubmittedAbsTime,
                               uint64_t *accumulatedGpuTimeNs) {
    if (!token) return static_cast<int32_t>(kIOReturnBadArgument);
    auto *nc = static_cast<IOAccelGarnetNativeClient *>(token);
    return nc->readGpuTime(lastSubmittedAbsTime, accumulatedGpuTimeNs)
               ? static_cast<int32_t>(kIOReturnSuccess)
               : static_cast<int32_t>(kIOReturnNotReady);
}

int32_t op_submitter_open(void *ctx, void *accel, void *task, void *securityId,
                          uint32_t type, void *userClient, void **tokenOut) {
    if (!tokenOut || !userClient) return static_cast<int32_t>(kIOReturnBadArgument);
    *tokenOut = nullptr;
    Dev *d = static_cast<Dev *>(ctx);
    bool live = false, isAccel = false, linkLive = false;
    GarnetDriver *owner = nullptr;
    if (gLinkLock) {
        IOLockLock(gLinkLock);
        live = d != nullptr && d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic;
        isAccel = live && accel != nullptr && accel == d->accel;
        linkLive = __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) != 0u;
        owner = gOwner;
        if (owner) owner->retain();
        IOLockUnlock(gLinkLock);
    }
    const uint32_t v = garnetmetal::native_open_verdict(
        type == GARNET_METAL_UC_GARNETN, live, isAccel, linkLive && owner != nullptr);
    if (v != garnetmetal::kOk) {
        if (owner) owner->release();
        return static_cast<int32_t>(v);
    }
    IOAccelGarnetNativeClient *nc = IOAccelGarnetNativeClient::createDelegated(
        static_cast<IOService *>(accel),
        static_cast<task_t>(task),
        securityId,
        type,
        static_cast<IOUserClient *>(userClient));
    owner->release();
    if (!nc) return static_cast<int32_t>(kIOReturnNotPrivileged);
    *tokenOut = nc;
    return static_cast<int32_t>(kIOReturnSuccess);
}

void op_submitter_close(void *, void *token, uint32_t flags) {
    if (!token) return;
    auto *nc = static_cast<IOAccelGarnetNativeClient *>(token);
    nc->closeDelegated((flags & GARNET_SUBMITTER_CLOSE_RELEASE) != 0u);
}

int32_t op_submitter_external_method(void *, void *token, uint32_t selector,
                                     void *args, void *dispatch, void *target, void *reference) {
    if (!token || !args) return static_cast<int32_t>(kIOReturnBadArgument);
    auto *nc = static_cast<IOAccelGarnetNativeClient *>(token);
    return static_cast<int32_t>(nc->externalMethod(
        selector,
        static_cast<IOExternalMethodArguments *>(args),
        static_cast<IOExternalMethodDispatch *>(dispatch),
        static_cast<OSObject *>(target),
        reference));
}

int32_t op_submitter_client_memory(void *, void *token, uint32_t type,
                                   uint32_t *options, void **memoryOut) {
    if (!token || !memoryOut) return static_cast<int32_t>(kIOReturnBadArgument);
    auto *nc = static_cast<IOAccelGarnetNativeClient *>(token);
    IOOptionBits opts = options ? static_cast<IOOptionBits>(*options) : 0u;
    IOMemoryDescriptor *md = nullptr;
    const IOReturn rc = nc->clientMemoryForType(type, options ? &opts : nullptr, &md);
    if (options) *options = static_cast<uint32_t>(opts);
    *memoryOut = md;
    return static_cast<int32_t>(rc);
}

int32_t op_get_telemetry_v3(void *ctx, struct GarnetTelemetryV3 *out) {
    if (!out) return static_cast<int32_t>(kIOReturnBadArgument);
    Dev *d = static_cast<Dev *>(ctx);
    if (!d || d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&d->magic, __ATOMIC_ACQUIRE) != kDevMagic ||
        __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) == 0u) {
        *out = GarnetTelemetryV3 {};
        return static_cast<int32_t>(kIOReturnNotReady);
    }
    return amdgpu::telemetry_v3_read(out);
}

void op_set_gpu_restart_callback(void *ctx, GarnetGpuRestartCallback cb, void *cbCtx) {
    Dev *d = static_cast<Dev *>(ctx);
    if (!cb) {
        amdgpu::n1c_set_gpu_restart_callback(nullptr, nullptr);
        return;
    }
    if (!d || d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&d->magic, __ATOMIC_ACQUIRE) != kDevMagic) {
        return;
    }
    amdgpu::n1c_set_gpu_restart_callback(cb, cbCtx);
}

int32_t op_describe_allocations(void *ctx, struct GarnetAllocEntry *entries,
                                uint32_t maxEntries, uint32_t *outCount,
                                struct GarnetAllocSummary *outSummary) {
    if (outCount) *outCount = 0u;
    if (outSummary) *outSummary = GarnetAllocSummary {};
    Dev *d = static_cast<Dev *>(ctx);
    if (!d || d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&d->magic, __ATOMIC_ACQUIRE) != kDevMagic ||
        __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) == 0u) {
        return static_cast<int32_t>(kIOReturnNotReady);
    }
    static_assert(sizeof(GarnetAllocEntry) == sizeof(amdgpu::GarnetPidAllocEntry),
                  "GarnetAllocEntry must match amdgpu::GarnetPidAllocEntry");
    static_assert(sizeof(GarnetAllocSummary) == sizeof(amdgpu::GarnetDriverAllocSummary),
                  "GarnetAllocSummary must match amdgpu::GarnetDriverAllocSummary");
    constexpr uint32_t kStackMax = 32u;
    const uint32_t cap = (entries && maxEntries > 0u)
                             ? ((maxEntries < kStackMax) ? maxEntries : kStackMax)
                             : 0u;
    amdgpu::GarnetPidAllocEntry tmp[kStackMax] {};
    uint32_t count = 0u;
    uint64_t drvVram = 0ull, drvGtt = 0ull;
    amdgpu::GarnetDriverAllocSummary sum {};
    const IOReturn rc = amdgpu::ioaccel_res_describe_allocations(
        cap ? tmp : nullptr, cap, &count, &drvVram, &drvGtt, &sum);
    if (rc != kIOReturnSuccess) return static_cast<int32_t>(rc);
    if (entries && count > 0u) {
        const uint32_t n = (count < cap) ? count : cap;
        for (uint32_t i = 0u; i < n; ++i) {
            entries[i].pid          = tmp[i].pid;
            entries[i].bo_count     = tmp[i].boCount;
            entries[i].vram_bytes   = tmp[i].vramBytes;
            entries[i].gtt_bytes    = tmp[i].gttBytes;
            entries[i].shared_bytes = tmp[i].sharedBytes;
        }
    }
    if (outCount) *outCount = count;
    if (outSummary) {
        outSummary->driver_vram_bytes = sum.driverVramBytes;
        outSummary->driver_gtt_bytes  = sum.driverGttBytes;
        outSummary->total_vram_bytes  = sum.totalVramBytes;
        outSummary->total_gtt_bytes   = sum.totalGttBytes;
        outSummary->pid_count         = sum.pidCount;
        outSummary->overflow_count    = sum.overflowCount;
    }
    return static_cast<int32_t>(kIOReturnSuccess);
}

int32_t op_set_resource_purgeable(void *ctx, void *resSelf, uint32_t requestedState,
                                  uint32_t *outOldState) {
    if (outOldState) *outOldState = GARNET_PURGE_NONVOLATILE;
    Dev *d = static_cast<Dev *>(ctx);
    if (!d || d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&d->magic, __ATOMIC_ACQUIRE) != kDevMagic ||
        __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) == 0u) {
        return static_cast<int32_t>(kIOReturnNotReady);
    }
    return static_cast<int32_t>(
        amdgpu::ioaccel_res_set_purgeable(resSelf, requestedState, outOldState));
}

int32_t op_get_display_triage(void *ctx, void *pipe, char *outText,
                              uint32_t outCap, uint32_t *outLen) {
    if (outLen) *outLen = 0u;
    if (!outText || outCap == 0u) return static_cast<int32_t>(kIOReturnBadArgument);
    outText[0] = '\0';
    Dev *d = static_cast<Dev *>(ctx);
    GarnetDriver *owner = nullptr;
    if (gLinkLock && d) {
        IOLockLock(gLinkLock);
        const bool live = (d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic);
        owner = live ? gOwner : nullptr;
        if (owner) owner->retain();
        IOLockUnlock(gLinkLock);
    }
    char fbBuf[160] {};
    char dpBuf[160] {};
    const bool haveFb = garnet_primary_fb_get_triage_data(owner, nullptr, fbBuf, sizeof(fbBuf));
    if (owner) owner->release();
    const size_t dpLen = rdna4disp_format_triage(pipe, dpBuf, sizeof(dpBuf));
    int n = 0;
    if (haveFb && fbBuf[0] != '\0' && dpLen > 0u) {
        n = snprintf(outText, outCap, "%s | %s", fbBuf, dpBuf);
    } else if (haveFb && fbBuf[0] != '\0') {
        n = snprintf(outText, outCap, "%s", fbBuf);
    } else if (dpLen > 0u) {
        n = snprintf(outText, outCap, "%s", dpBuf);
    } else {
        return static_cast<int32_t>(kIOReturnNotReady);
    }
    if (n <= 0) {
        outText[0] = '\0';
        return static_cast<int32_t>(kIOReturnError);
    }
    const uint32_t written = (static_cast<uint32_t>(n) >= outCap)
                                 ? (outCap - 1u)
                                 : static_cast<uint32_t>(n);
    if (outLen) *outLen = written;
    return static_cast<int32_t>(kIOReturnSuccess);
}

int32_t op_get_vrr_stamp_info(void *ctx, void *pipe, struct GarnetVrrStampSnapshot *outInfo) {
    (void)pipe;
    if (!outInfo) return static_cast<int32_t>(kIOReturnBadArgument);
    *outInfo = GarnetVrrStampSnapshot {};
    Dev *d = static_cast<Dev *>(ctx);
    GarnetDriver *owner = nullptr;
    if (gLinkLock && d) {
        IOLockLock(gLinkLock);
        const bool live = (d == __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) && d->magic == kDevMagic);
        owner = live ? gOwner : nullptr;
        if (owner) owner->retain();
        IOLockUnlock(gLinkLock);
    }
    rdna4fbprimary::VrrStampInfo vi {};
    const bool ok = garnet_primary_fb_vrr_stamp_info(owner, &vi);
    if (owner) owner->release();
    if (!ok) return static_cast<int32_t>(kIOReturnNotReady);
    outInfo->version         = vi.version;
    outInfo->active_otg      = vi.activeOtg;
    outInfo->flags           = vi.flags;
    outInfo->min_hz          = vi.minHz;
    outInfo->max_hz          = vi.maxHz;
    outInfo->nominal_hz      = vi.nominalHz;
    outInfo->vbl_period_us   = vi.vblPeriodUs;
    outInfo->reserved0       = 0u;
    outInfo->vbl_count       = vi.vblCount;
    outInfo->last_vbl_ns     = vi.lastVblNs;
    outInfo->mode_generation = vi.modeGeneration;
    return static_cast<int32_t>(kIOReturnSuccess);
}

// Software-only lifecycle state coordination (never touches HW or acquires blocking locks).
void op_notify_lifecycle(void *ctx, uint32_t event, uint64_t arg0, uint64_t arg1) {
    (void)ctx;
    (void)arg1;
    switch (event) {
    case GARNET_LIFECYCLE_WILL_SLEEP:
        __atomic_store_n(&gAccelSuspended, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gAccelSleepEpoch, arg0, __ATOMIC_RELEASE);
        break;
    case GARNET_LIFECYCLE_DID_WAKE:
        __atomic_store_n(&gAccelSuspended, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gAccelWakeEpoch, arg0, __ATOMIC_RELEASE);
        break;
    case GARNET_LIFECYCLE_MODE_WILL_CHG:
        rdna4disp_on_dm_mode_change(true, arg0);
        break;
    case GARNET_LIFECYCLE_MODE_DID_CHG:
        rdna4disp_on_dm_mode_change(false, arg0);
        break;
    default:
        break;
    }
}

int32_t op_submit_swap_copy(void *ctx, void *accel, void *event, void *srcRes, void *dstRes) {
    (void)accel;
    (void)event;
    Dev *d = static_cast<Dev *>(ctx);
    if (!d || d != __atomic_load_n(&gDev, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&d->magic, __ATOMIC_ACQUIRE) != kDevMagic) {
        return static_cast<int32_t>(kIOReturnNotReady);
    }
    if (!srcRes || !dstRes ||
        !rdna4disp::kptr_ok(reinterpret_cast<uintptr_t>(srcRes)) ||
        !rdna4disp::kptr_ok(reinterpret_cast<uintptr_t>(dstRes))) {
        return static_cast<int32_t>(kIOReturnBadArgument);
    }
    if (amdgpu::n1c_hung()) return static_cast<int32_t>(kIOReturnAborted);
    rdna4disp_note_swap_copy(srcRes, dstRes);
    return static_cast<int32_t>(kIOReturnSuccess);
}

const GarnetMetalOps gOps = {
    /* magic        */ GARNET_METAL_OPS_MAGIC,
    /* abi          */ GARNET_METAL_ABI,
    /* size         */ static_cast<uint32_t>(sizeof(GarnetMetalOps)),
    /* kext_build   */ GARNET_KEXT_BUILD,
    /* flags        */ garnetmetal::kOpsFlags,
    /* reserved0    */ 0u,
    /* device_open  */ &op_device_open,
    /* device_close */ &op_device_close,
    /* populate_cfg */ &op_populate_config,
    /* stamp_memory */ &op_stamp_memory,
    /* stamp_va     */ &op_stamp_va,
    /* task_window  */ &op_task_window,
    /* factory_mask */ &op_factory_mask,
    /* mm_hook      */ &op_mm_hook,
    /* trace        */ &op_trace,
    /* vhook        */ &op_vhook,
    /* caps         */ garnetmetal::kOpsCaps,
    /* reserved1    */ 0ull,
    /* disp_flags   */ GARNET_DISP_F_ON,
    /* reserved2    */ 0u,
    /* disp_hook    */ &op_disp_hook,
    /* pci_device   */ &op_pci_device,
    /* native_open  */ &op_native_open,
    /* pre_register */ &op_pre_register,
    /* get_telem    */ &op_get_telemetry,
    /* get_telem_v2 */ &op_get_telemetry_v2,
    /* get_gpu_time */ &op_get_client_gpu_time,
    /* sub_open     */ &op_submitter_open,
    /* sub_close    */ &op_submitter_close,
    /* sub_extmeth  */ &op_submitter_external_method,
    /* sub_clmem    */ &op_submitter_client_memory,
    /* get_telem_v3 */ &op_get_telemetry_v3,
    /* restart_cb   */ &op_set_gpu_restart_callback,
    /* desc_allocs  */ &op_describe_allocations,
    /* set_purge    */ &op_set_resource_purgeable,
    /* disp_triage  */ &op_get_display_triage,
    /* vrr_stamp    */ &op_get_vrr_stamp_info,
    /* lifecycle    */ &op_notify_lifecycle,
    /* swap_copy    */ &op_submit_swap_copy,
};

const GarnetMetalOps gOpsOff = {
    /* magic        */ GARNET_METAL_OPS_MAGIC,
    /* abi          */ GARNET_METAL_ABI,
    /* size         */ static_cast<uint32_t>(sizeof(GarnetMetalOps)),
    /* kext_build   */ GARNET_KEXT_BUILD,
    /* flags        */ garnetmetal::kOpsFlags,
    /* reserved0    */ 0u,
    /* device_open  */ &op_device_open,
    /* device_close */ &op_device_close,
    /* populate_cfg */ &op_populate_config,
    /* stamp_memory */ &op_stamp_memory,
    /* stamp_va     */ &op_stamp_va,
    /* task_window  */ &op_task_window,
    /* factory_mask */ &op_factory_mask,
    /* mm_hook      */ &op_mm_hook,
    /* trace        */ &op_trace,
    /* vhook        */ &op_vhook,
    /* caps         */ garnetmetal::kOpsCaps,
    /* reserved1    */ 0ull,
    /* disp_flags   */ 0u,
    /* reserved2    */ 0u,
    /* disp_hook    */ nullptr,
    /* pci_device   */ nullptr,
    /* native_open  */ &op_native_open,
    /* pre_register */ &op_pre_register,
    /* get_telem    */ &op_get_telemetry,
    /* get_telem_v2 */ &op_get_telemetry_v2,
    /* get_gpu_time */ &op_get_client_gpu_time,
    /* sub_open     */ &op_submitter_open,
    /* sub_close    */ &op_submitter_close,
    /* sub_extmeth  */ &op_submitter_external_method,
    /* sub_clmem    */ &op_submitter_client_memory,
    /* get_telem_v3 */ &op_get_telemetry_v3,
    /* restart_cb   */ &op_set_gpu_restart_callback,
    /* desc_allocs  */ &op_describe_allocations,
    /* set_purge    */ &op_set_resource_purgeable,
    /* disp_triage  */ &op_get_display_triage,
    /* vrr_stamp    */ &op_get_vrr_stamp_info,
    /* lifecycle    */ &op_notify_lifecycle,
    /* swap_copy    */ &op_submit_swap_copy,
};

} // namespace

namespace garnet_accel_link {

const GarnetMetalOps *ops() {
    IOService *svc = garnet_driver_service_retained();
    GarnetDriver *drv = svc ? static_cast<GarnetDriver *>(svc) : nullptr;
    const bool dispActive = drv ? garnet_boot_display_active(drv) : false;
    if (svc) svc->release();
    return dispActive ? &gOps : &gOpsOff;
}

IOReturn offer(GarnetDriver *d) {
    IOService *pci = garnet_driver_pci();
    if (!d || !pci) return kIOReturnNotReady;
    if (!garnet_watchdog_accel_gate_open()) return kIOReturnNotPermitted;
    ensure_link_lock();
    if (!gLinkLock) return kIOReturnNoMemory;
    IOLockLock(gLinkLock);
    gOwner = d;
    IOLockUnlock(gLinkLock);
    pci->setProperty("Garnet,BuildUUID", GARNET_BUILD_UUID_STR);
    pci->setProperty(GARNET_METAL_LINK_PROPERTY, kOSBooleanTrue);
    pci->registerService(kIOServiceAsynchronous);
    return kIOReturnSuccess;
}

void rematch(GarnetDriver *d) {
    (void)d;
    IOService *pci = garnet_driver_pci();
    if (pci) {
        pci->setProperty("Garnet,BuildUUID", GARNET_BUILD_UUID_STR);
        pci->setProperty(GARNET_METAL_LINK_PROPERTY, kOSBooleanTrue);
        pci->registerService(kIOServiceAsynchronous);
    }
}

void withdraw_offer(GarnetDriver *d) {
    (void)d;
    IOService *pci = garnet_driver_pci();
    if (pci) {
        pci->removeProperty(GARNET_METAL_LINK_PROPERTY);
        pci->removeProperty("Garnet,BuildUUID");
    }
}

IOService *accelerator() {
    if (!gLinkLock) return nullptr;
    IOLockLock(gLinkLock);
    Dev *d = __atomic_load_n(&gDev, __ATOMIC_ACQUIRE);
    IOService *acc = (d && d->magic == kDevMagic) ? static_cast<IOService *>(d->accel) : nullptr;
    IOLockUnlock(gLinkLock);
    return acc;
}

void hung_latched() {
    const bool nextSticky = garnetmetal::ready_sticky_after(
        __atomic_load_n(&gReadyNo, __ATOMIC_ACQUIRE) != 0u, true);
    __atomic_store_n(&gReadyNo, nextSticky ? 1u : 0u, __ATOMIC_RELEASE);
    rdna4disp_on_hung_latched();
    if (!gLinkLock) return;
    IOLockLock(gLinkLock);
    IOService *acc = gAccel;
    if (acc) acc->retain();
    GarnetDriver *owner = gOwner;
    if (owner) owner->retain();
    IOLockUnlock(gLinkLock);
    if (acc) {
        acc->setProperty("Garnet,Ready", static_cast<uint64_t>(garnetmetal::kReadyNo), 32);
        acc->release();
    }
    if (owner) {
        // The recovery service saves the driver log when it sees this.
        owner->setProperty("Garnet,Hung", true);
        owner->release();
    }
}

bool ready() {
    return __atomic_load_n(&gLinked, __ATOMIC_ACQUIRE) != 0u &&
           __atomic_load_n(&gReadyNo, __ATOMIC_ACQUIRE) == 0u &&
           !amdgpu::n1c_hung();
}

void shutdown(GarnetDriver *d) {
    withdraw_offer(d);
    IOService *acc = nullptr;
    if (gLinkLock) {
        IOLockLock(gLinkLock);
        gOwner = nullptr;
        acc = gAccel;
        gAccel = nullptr;
        __atomic_store_n(&gLinked, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(gLinkLock);
    } else {
        __atomic_store_n(&gLinked, 0u, __ATOMIC_RELEASE);
    }
    // Unregister GPU restart callback and disarm gate byte first while acc is still retained.
    amdgpu::n1c_set_gpu_restart_callback(nullptr, nullptr);
    rdna4disp_on_unlink();
    if (acc) {
        acc->terminate();
        acc->release();
        MNLOG("accelerator terminated at kext stop");
    }
    rdna4disp_shutdown();
}

} // namespace garnet_accel_link
