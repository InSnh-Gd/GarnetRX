//
//  accel_latebind.cpp — Opt-in BootKC deferred IOAcceleratorFamily2 + IOFramebuffer
//  runtime late-binding for GarnetAccel.kext (GARNET_BOOTKC_LATEBIND=1).
//
//  No static links to com.apple.iokit.IOAcceleratorFamily2 or
//  com.apple.iokit.IOGraphicsFamily. Fail-closed on any slide, UUID, class size,
//  vtable terminator, prologue, or 14-class gate_compare() mismatch.
//
#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

#ifndef GARNET_BUILD_UUID_STR
#define GARNET_BUILD_UUID_STR "00000000000000000000000000000000"
#endif

#if GARNET_BOOTKC_LATEBIND

#include "accel_latebind.hpp"
#include "accel_latebind_pure.h"
#include "GarnetPciIds.h"
#include "GarnetUserspaceABI.h"
#include "garnetaccel_pure.h"
#include "GarnetDisplayOps.h"
#include "GarnetMetalOps.h"

#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSOrderedSet.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORangeAllocator.h>
#include <IOKit/IOReportTypes.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IOGraphicsInterfaceTypes.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSOrderedSet.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <sys/vnode.h>

extern "C" {
extern kmod_info_t kmod_info;
void *garnetaccel_osobject_new(size_t size) __asm__("__ZN8OSObjectnwEm");
void  garnetaccel_osobject_delete(void *ptr, size_t size) __asm__("__ZN8OSObjectdlEPvm");
}

#ifndef FREAD
#define FREAD 0x0001
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0x0100
#endif
#ifndef VNODE_LOOKUP_NOFOLLOW
#define VNODE_LOOKUP_NOFOLLOW 0x01
#endif

#include "GarnetKextLock.h"

namespace garnetaccel_latebind {

namespace {

using ParentC2Fn           = void (*)(void *self, const OSMetaClass *meta);
using ParentD2Fn           = void (*)(void *self);
using InitConfigFn         = void (*)(void *self);
using TaskInitFn           = bool (*)(void *self, void *accel, uint32_t kind, IORangeAllocator **ra);
using FbHandleEventFn      = IOReturn (*)(void *self, int event, void *info);
using StatsAddChannelFn    = void (*)(void *self, const char *name, uint64_t chId);
using StatsSetChannelValFn = void (*)(void *self, uint64_t chId, uint64_t value);
using ReportGpuRestartFn   = void (*)(void *self, void *submitter, const char *reason, uint32_t flags, uint64_t extra);
using AllocDeclareSysMemFn = void (*)(void *allocInfo, uint64_t bytes, int32_t pid, const char *desc);
using PipeReportVrrFn      = void (*)(void *pipe, const garnetaccel::VrrStampWire *info);

constexpr size_t kHdrReadCap = 256u * 1024u;
constexpr size_t kSubHdrReadLen = 16384u;

class AccelLateMetaClass final : public OSMetaClass {
public:
    using AllocFn = OSObject *(*)(const OSMetaClass *meta, uint32_t classIdx);

    static void *operator new(size_t, void *p) noexcept { return p; }
    using OSMetaClass::operator delete;

    AccelLateMetaClass(const char *name, const OSMetaClass *superMeta,
                       unsigned int size, uint32_t classIdx, AllocFn allocFn)
        : OSMetaClass(name, superMeta, size), fClassIdx(classIdx), fAlloc(allocFn) {}

    OSObject *alloc() const override {
        return fAlloc ? fAlloc(this, fClassIdx) : nullptr;
    }

private:
    uint32_t fClassIdx;
    AllocFn  fAlloc;
};

const OSMetaClass *lookup_metaclass(const char *name) {
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(name);
    if (!sym) return nullptr;
    const OSMetaClass *mc = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return mc;
}

bool read_exact_vnode(vnode_t vp, vfs_context_t ctx, off_t offset, void *buf, size_t len) {
    uint8_t *dst = static_cast<uint8_t *>(buf);
    size_t done = 0u;
    while (done < len) {
        const size_t chunk = (len - done > 0x100000u) ? 0x100000u : (len - done);
        int resid = 0;
        const int err = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(dst + done),
                                static_cast<int>(chunk), offset + static_cast<off_t>(done),
                                UIO_SYSSPACE, 0, vfs_context_ucred(ctx), &resid,
                                vfs_context_proc(ctx));
        if (err != 0) return false;
        const size_t got = chunk - static_cast<size_t>(resid);
        if (got == 0u) return false;
        done += got;
    }
    return true;
}

struct AccelResolvedSlots {
    uint16_t accelFree, accelProbe, accelStart, accelStop;
    uint16_t accelNewUC5, accelNewUC4;
    uint16_t accelSubmitSwapCopy, accelWillSleep, accelDidWake, accelDescribeAllocs;
    uint16_t accelNewSharedUC, accelNewDisplayPipe, accelNewStatistics, accelNewCommandQueue;
    uint16_t emInit, emSetStampBase, emEventTimeout, emEnableStampIrq, emDisableStampIrq;
    uint16_t mmFree;
    uint16_t vmFree, vmSetPurgeable;
    uint16_t resFree, resInitialize, resPrepare, resComplete, resPageon, resPageoff;
    uint16_t sharedUcExtMethod;
    uint16_t cmdqGetOwningTask, cmdqGetGPUTask, cmdqGetOwningTaskPid, cmdqAffectedByReset, cmdqShouldNoop;
    uint16_t cmdqStart, cmdqProcSegCmd, cmdqParseSegList, cmdqCanSubmit, cmdqPauseSubmit;
    uint16_t pipeInitFbRes, pipeValidateTxn, pipePerformTxn, pipeIsTxnComplete, pipeSubmitTxn, pipeTriage;
    uint16_t statsWritePerf, statsSetupChannels, statsConfigureReport, statsUpdateReport;
    bool     ioreportAvailable;
    uint16_t subFree, subSerializeProps, subStart, subStop;
    uint16_t subExtMethod, subClientClose, subClientMemForType;
    uint16_t fbSetProperties, fbStart, fbStop, fbDoI2CRequest, fbSetGammaTable5, fbGetVRAMRange, fbEnableController;
    uint16_t fbSetDisplayMode, fbGetStartupMode, fbSetCLUT, fbSetGammaTable4;
    uint16_t fbSetAttr, fbGetAttr, fbGetTimingInfo, fbValidateTiming, fbSetDetailedTimings;
    uint16_t fbGetConnCount, fbSetAttrConn, fbGetAttrConn;
    uint16_t fbConvertCursor, fbSetCursorImage, fbSetCursorState;
    bool     fbCursorAvailable;
    uint16_t fbHasDDC, fbGetDDCBlock, fbRegisterIrq, fbUnregisterIrq, fbSetIrqState;
};

struct LateClassSlot {
    const OSMetaClass *parentMeta    { nullptr };
    const uintptr_t   *parentVt      { nullptr };
    ParentC2Fn         parentC2      { nullptr };
    ParentD2Fn         parentD2      { nullptr };
    uint32_t           parentSize    { 0u };
    uint32_t           extraOff      { 0u };
    uint32_t           instanceBytes { 0u };
    uint32_t           nSlots        { 0u };
    uintptr_t          leafVt[kMaxClassSlots + kVtableHeaderPtrs + 1u] {};
    alignas(AccelLateMetaClass) uint8_t metaBuf[sizeof(AccelLateMetaClass)] {};
    AccelLateMetaClass *leafMeta     { nullptr };
};

struct AccelLateBindRuntime {
    IOLock              *lock             { nullptr };
    bool                 armed            { false };
    bool                 classesRegistered { false };
    uint32_t             deferredPublished { 0u };
    uint32_t             workerRunning    { 0u };
    uint32_t             stopping         { 0u };
    int                  wakeEvent        { 0 };
    int                  doneEvent        { 0 };
    AccelLateBindVerdict verdict          { AccelLateBindVerdict::kDisabled };
    uint32_t             totalSlots       { 0u };
    const GarnetMetalOps *ops             { nullptr };
    void                *ctx              { nullptr };
    InitConfigFn         initConfigFn         { nullptr };
    TaskInitFn           taskInitFn           { nullptr };
    FbHandleEventFn      fbHandleEventFn      { nullptr };
    StatsAddChannelFn    statsAddChannelFn    { nullptr };
    StatsSetChannelValFn statsSetChannelValFn { nullptr };
    ReportGpuRestartFn   reportGpuRestartFn   { nullptr };
    AllocDeclareSysMemFn allocDeclareSysMemFn { nullptr };
    PipeReportVrrFn      pipeReportVrrFn      { nullptr };
    bool                 ioreportAvailable    { false };
    garnetaccel::DisplayMachineLifecycleState dmLifecycle {};
    AccelResolvedSlots   slots            {};
    LateClassSlot        classes[kAccelClassCount] {};
};

AccelLateBindRuntime gLate {};

uint64_t accel_lb_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

uint32_t accel_lb_elapsed_ms(uint64_t startNs) {
    const uint64_t cur = accel_lb_now_ns();
    return (cur >= startNs) ? static_cast<uint32_t>((cur - startNs) / 1000000ull) : 0u;
}

void ensure_accel_lb_lock() {
    if (gLate.lock) return;
    IOLock *l = IOLockAlloc();
    if (l && !OSCompareAndSwapPtr(nullptr, l, &gLate.lock)) IOLockFree(l);
}

bool all_parent_metaclasses_resident() {
    for (uint32_t i = 0u; i < kAccelClassCount; ++i) {
        if (!lookup_metaclass(kAccel15ClassSpecs[i].parentName)) return false;
    }
    return true;
}

bool aux_killswitch_allows() {
    uint32_t v = 0u;
    const bool present = PE_parse_boot_argn("garnet-aux", &v, sizeof(v));
    return garnetaccel::aux_enabled(present, v);
}

bool ioreport_killswitch_allows() {
    if (!aux_killswitch_allows()) return false;
    uint32_t v = 1u;
    const bool present = PE_parse_boot_argn("garnet-ioreport", &v, sizeof(v));
    return garnetaccel::ioreport_enabled(present, v);
}

bool bootkc_optin_allows() {
    uint32_t v = 0u;
    const bool present = PE_parse_boot_argn("garnet-bootkc", &v, sizeof(v));
    return bootkc_accel_enabled(true, aux_killswitch_allows(), present, v);
}

#include "accel_latebind_delegates_accel.inc"
#include "accel_latebind_delegates_fb.inc"

bool set_accel_dict_str(OSDictionary *dict, const char *key, const char *val) {
    OSString *s = OSString::withCString(val);
    if (!s) return false;
    const bool ok = dict->setObject(key, s);
    s->release();
    return ok;
}

bool read_exact_vnode(vnode_t vp, vfs_context_t ctx, off_t offset, void *buf, size_t len);

garnet_uabi::GarnetUabiVerdict probe_userspace_abi(garnet_uabi::GarnetUabiDetail &detailOut, bool &gateBypassedOut) {
    detailOut = garnet_uabi::GarnetUabiDetail {};
    gateBypassedOut = false;

    uint32_t gateArg = 1u;
    if (PE_parse_boot_argn("garnet-uabi-gate", &gateArg, sizeof(gateArg)) && gateArg == 0u) {
        gateBypassedOut = true;
        return garnet_uabi::GarnetUabiVerdict::kOk;
    }

    vfs_context_t ctx = vfs_context_current();
    if (!ctx) return garnet_uabi::GarnetUabiVerdict::kMissing;

    vnode_t vp = nullptr;
    if (vnode_open(garnet_uabi::kGarnetUabiPath, FREAD | O_NOFOLLOW, 0,
                   VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0 || !vp) {
        return garnet_uabi::GarnetUabiVerdict::kMissing;
    }

    bool attrsOk = false;
    if (vnode_isreg(vp) != 0 && vnode_islnk(vp) == 0) {
        struct vnode_attr va {};
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_uid);
        VATTR_WANTED(&va, va_mode);
        VATTR_WANTED(&va, va_data_size);
        if (vnode_getattr(vp, &va, ctx) == 0 &&
            VATTR_IS_SUPPORTED(&va, va_uid) &&
            VATTR_IS_SUPPORTED(&va, va_mode) &&
            VATTR_IS_SUPPORTED(&va, va_data_size) &&
            va.va_uid == 0u &&
            (va.va_mode & 0022u) == 0u &&
            va.va_data_size == garnet_uabi::kGarnetUabiRecordBytes) {
            attrsOk = true;
        }
    }

    uint8_t raw[garnet_uabi::kGarnetUabiRecordBytes] {};
    const bool readOk = attrsOk && read_exact_vnode(vp, ctx, 0, raw, sizeof(raw));
    (void)vnode_close(vp, FREAD, ctx);
    if (!readOk) {
        return garnet_uabi::GarnetUabiVerdict::kBadFormat;
    }

    return garnet_uabi::garnet_uabi_check(raw, sizeof(raw),
                                          garnet_uabi::kGarnetUabiExpectedUc,
                                          garnet_uabi::kGarnetUabiNativeMajor,
                                          garnet_uabi::kGarnetUabiNativeMinor,
                                          &detailOut);
}

void publish_uabi_status_on_linked_pci(garnet_uabi::GarnetUabiVerdict verdict,
                                       const garnet_uabi::GarnetUabiDetail &detail,
                                       bool publishAccel) {
    char abiStr[64] {};
    if (verdict == garnet_uabi::GarnetUabiVerdict::kMismatch) {
        snprintf(abiStr, sizeof(abiStr), "mismatch:%u.%u.%u",
                 detail.ucAbi,
                 static_cast<unsigned>(detail.nativeMajor),
                 static_cast<unsigned>(detail.nativeMinMinor));
    } else {
        snprintf(abiStr, sizeof(abiStr), "%s", garnet_uabi::verdict_name(verdict));
    }
    const char *tierStr = publishAccel ? "full" : "display-only";

    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    if (!match) return;
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) return;
    while (OSObject *obj = it->getNextObject()) {
        IOService *svc = OSDynamicCast(IOService, obj);
        if (!svc) continue;
        if (svc->getProperty("Garnet,AccelLink") == kOSBooleanTrue) {
            svc->setProperty("Garnet,UserspaceABI", abiStr);
            svc->setProperty("Garnet,Tier", tierStr);
        }
    }
    it->release();
}

void publish_deferred_accel_personalities() {
    if (__atomic_load_n(&gLate.stopping, __ATOMIC_ACQUIRE) != 0u ||
        !__atomic_load_n(&gLate.armed, __ATOMIC_ACQUIRE) ||
        !gIOCatalogue) {
        return;
    }
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gLate.deferredPublished, &expected, 1u,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }

    garnet_uabi::GarnetUabiDetail uabiDet {};
    bool uabiBypassed = false;
    const garnet_uabi::GarnetUabiVerdict uabiVerdict = probe_userspace_abi(uabiDet, uabiBypassed);
    const bool publishAccel = (uabiVerdict == garnet_uabi::GarnetUabiVerdict::kOk);
    publish_uabi_status_on_linked_pci(uabiVerdict, uabiDet, publishAccel);
    IOLog("garnetaccel: userspace G-ABI gate=%s%s tier=%s\n",
          garnet_uabi::verdict_name(uabiVerdict),
          uabiBypassed ? " (garnet-uabi-gate=0)" : "",
          publishAccel ? "full" : "display-only");

    auto buildFbPersonality = [](uint32_t dispIdx) -> OSDictionary * {
        OSDictionary *d = OSDictionary::withCapacity(6u);
        OSDictionary *pm = OSDictionary::withCapacity(1u);
        OSNumber *idxNum = OSNumber::withNumber(static_cast<unsigned long long>(dispIdx), 32u);
        const bool ok =
            d && pm && idxNum &&
            pm->setObject("GarnetDisplayIndex", idxNum) &&
            set_accel_dict_str(d, "CFBundleIdentifier", "org.garnet.accel") &&
            set_accel_dict_str(d, "IOClass", "GarnetFramebuffer") &&
            set_accel_dict_str(d, "IOMatchCategory", "IOFramebuffer") &&
            d->setObject("IOPropertyMatch", pm) &&
            set_accel_dict_str(d, "IOProviderClass", "GarnetDisplayNub");
        if (idxNum) idxNum->release();
        if (pm) pm->release();
        if (!ok && d) { d->release(); d = nullptr; }
        return d;
    };

    // Publish secondary GarnetFramebuffer personalities unconditionally once armed.
    OSDictionary *fb1Dict = buildFbPersonality(1u);
    OSDictionary *fb2Dict = buildFbPersonality(2u);
    OSDictionary *fb3Dict = buildFbPersonality(3u);
    OSDictionary *fb4Dict = buildFbPersonality(4u);
    OSArray *fbArr = OSArray::withCapacity(4u);
    if (fb1Dict && fb2Dict && fb3Dict && fb4Dict && fbArr &&
        fbArr->setObject(fb1Dict) && fbArr->setObject(fb2Dict) &&
        fbArr->setObject(fb3Dict) && fbArr->setObject(fb4Dict)) {
        (void)gIOCatalogue->addDrivers(fbArr, /*doNubMatching=*/true);
    }
    if (fbArr) fbArr->release();
    if (fb4Dict) fb4Dict->release();
    if (fb3Dict) fb3Dict->release();
    if (fb2Dict) fb2Dict->release();
    if (fb1Dict) fb1Dict->release();

    // Publish GarnetAccelerator only when the userspace G-ABI descriptor matches.
    if (!publishAccel) {
        return;
    }

    OSDictionary *accDict = OSDictionary::withCapacity(9u);
    OSDictionary *propMatch = OSDictionary::withCapacity(2u);
    OSNumber *scoreNum = OSNumber::withNumber(1000ULL, 32u);
    OSArray *accArr = OSArray::withCapacity(1u);
    const bool builtAcc =
        accDict && propMatch && scoreNum && accArr &&
        propMatch->setObject("Garnet,AccelLink", kOSBooleanTrue) &&
        set_accel_dict_str(propMatch, "Garnet,BuildUUID", GARNET_BUILD_UUID_STR) &&
        set_accel_dict_str(accDict, "CFBundleIdentifier", "org.garnet.accel") &&
        set_accel_dict_str(accDict, "IOClass", "GarnetAccelerator") &&
        set_accel_dict_str(accDict, "IOMatchCategory", "IOAccelerator") &&
        set_accel_dict_str(accDict, "IOPCIPrimaryMatch", GARNET_IOPCI_PRIMARY_MATCH) &&
        accDict->setObject("IOProbeScore", scoreNum) &&
        accDict->setObject("IOPropertyMatch", propMatch) &&
        set_accel_dict_str(accDict, "IOProviderClass", "IOPCIDevice") &&
        set_accel_dict_str(accDict, "MetalPluginClassName", "GarnetDevice") &&
        set_accel_dict_str(accDict, "MetalPluginName", "GarnetMetal") &&
        accArr->setObject(accDict);
    if (builtAcc) (void)gIOCatalogue->addDrivers(accArr, /*doNubMatching=*/true);
    if (accArr) accArr->release();
    if (scoreNum) scoreNum->release();
    if (propMatch) propMatch->release();
    if (accDict) accDict->release();
}

bool read_subimage_symtab(vnode_t vp, vfs_context_t ctx, uint64_t fileSize,
                          const FilesetEntrySlice &slice, SubimageMeta &metaOut,
                          uint8_t *&nlistOut, size_t &nlistBytesOut,
                          uint8_t *&strOut, size_t &strBytesOut) {
    nlistOut = nullptr;
    strOut = nullptr;
    nlistBytesOut = 0u;
    strBytesOut = 0u;

    uint8_t *subBuf = static_cast<uint8_t *>(IOMalloc(kSubHdrReadLen));
    if (!subBuf) return false;
    const size_t hdrLen = (fileSize - slice.fileoff < kSubHdrReadLen)
        ? static_cast<size_t>(fileSize - slice.fileoff) : kSubHdrReadLen;
    const bool hdrOk = read_exact_vnode(vp, ctx, static_cast<off_t>(slice.fileoff), subBuf, hdrLen) &&
                       parse_subimage_meta(subBuf, hdrLen, fileSize, true, metaOut);
    IOFree(subBuf, kSubHdrReadLen);
    if (!hdrOk) return false;

    const size_t nlBytes = static_cast<size_t>(metaOut.nsyms) * 16u;
    const size_t stBytes = static_cast<size_t>(metaOut.strsize);
    uint8_t *nl = static_cast<uint8_t *>(IOMalloc(nlBytes));
    uint8_t *st = static_cast<uint8_t *>(IOMalloc(stBytes));
    if (!nl || !st ||
        !read_exact_vnode(vp, ctx, static_cast<off_t>(metaOut.symoff), nl, nlBytes) ||
        !read_exact_vnode(vp, ctx, static_cast<off_t>(metaOut.stroff), st, stBytes)) {
        if (nl) IOFree(nl, nlBytes);
        if (st) IOFree(st, stBytes);
        return false;
    }
    nlistOut = nl;
    nlistBytesOut = nlBytes;
    strOut = st;
    strBytesOut = stBytes;
    return true;
}

AccelLateBindVerdict try_latebind_bootkc_once(bool requestDemandLoad) {
    if (requestDemandLoad) {
        if (!lookup_metaclass("IOFramebuffer")) {
            (void)OSKextLoadKextWithIdentifier(kIOGraphicsBundleID);
        }
        if (!lookup_metaclass("IOGraphicsAccelerator2")) {
            (void)OSKextLoadKextWithIdentifier(kIOAccel2BundleID);
        }
    }

    // Every one of the 15 parent OSMetaClass singletons must be resident.
    for (uint32_t i = 0u; i < kAccelClassCount; ++i) {
        const OSMetaClass *mc = lookup_metaclass(kAccel15ClassSpecs[i].parentName);
        if (!mc) {
            return AccelLateBindVerdict::kSymbolResolutionFailed;
        }
        gLate.classes[i].parentMeta = mc;
    }

    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = nullptr;
    if (!ctx || vnode_open(kSysKCPath, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0 || !vp) {
        return AccelLateBindVerdict::kSysKcIoFailed;
    }

    struct vnode_attr va {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) != 0 || !VATTR_IS_SUPPORTED(&va, va_data_size)) {
        vnode_close(vp, FREAD, ctx);
        return AccelLateBindVerdict::kSysKcIoFailed;
    }
    const uint64_t fileSize = static_cast<uint64_t>(va.va_data_size);
    if (fileSize < 64ULL || fileSize > kMaxSysKCFileBytes) {
        vnode_close(vp, FREAD, ctx);
        return AccelLateBindVerdict::kSysKcIoFailed;
    }

    const size_t topReadLen = (fileSize < kHdrReadCap) ? static_cast<size_t>(fileSize) : kHdrReadCap;
    uint8_t *topBuf = static_cast<uint8_t *>(IOMalloc(topReadLen));
    FilesetEntrySlice accSlice {};
    FilesetEntrySlice gfxSlice {};
    const bool fsOk = topBuf &&
                      read_exact_vnode(vp, ctx, 0, topBuf, topReadLen) &&
                      parse_fileset_entry(topBuf, topReadLen, fileSize, kIOAccel2BundleID, accSlice) &&
                      parse_fileset_entry(topBuf, topReadLen, fileSize, kIOGraphicsBundleID, gfxSlice);
    if (topBuf) IOFree(topBuf, topReadLen);
    if (!fsOk) {
        vnode_close(vp, FREAD, ctx);
        return AccelLateBindVerdict::kSysKcIoFailed;
    }

    SubimageMeta accDiskMeta {}, gfxDiskMeta {};
    uint8_t *accNl = nullptr, *accStr = nullptr, *gfxNl = nullptr, *gfxStr = nullptr;
    size_t accNlBytes = 0u, accStrBytes = 0u, gfxNlBytes = 0u, gfxStrBytes = 0u;
    const bool symReadOk =
        read_subimage_symtab(vp, ctx, fileSize, accSlice, accDiskMeta, accNl, accNlBytes, accStr, accStrBytes) &&
        read_subimage_symtab(vp, ctx, fileSize, gfxSlice, gfxDiskMeta, gfxNl, gfxNlBytes, gfxStr, gfxStrBytes);
    vnode_close(vp, FREAD, ctx);
    auto freeSymtabs = [&]() {
        if (accNl)  { IOFree(accNl, accNlBytes);   accNl = nullptr; }
        if (accStr) { IOFree(accStr, accStrBytes); accStr = nullptr; }
        if (gfxNl)  { IOFree(gfxNl, gfxNlBytes);   gfxNl = nullptr; }
        if (gfxStr) { IOFree(gfxStr, gfxStrBytes); gfxStr = nullptr; }
    };
    if (!symReadOk) {
        freeSymtabs();
        return AccelLateBindVerdict::kSysKcIoFailed;
    }

    // Heap-allocate large scratch tables so init_latebind_bootkc stays well under the 4 KiB kernel stack guard.
    struct LateBindScratch {
        SymbolQuery          accQ[(kAccelClassCount - 1u) * 4u + 4u];
        SymbolQuery          gfxQ[5u];
        ObservedClassBinding bindings[kAccelClassCount];
        AccelResolvedLayout  resolvedLayout;
        OverrideScratch      overrides;
        AccelResolvedSlots   resolvedSlots;
    };
    LateBindScratch *sc = static_cast<LateBindScratch *>(IOMalloc(sizeof(LateBindScratch)));
    if (!sc) {
        freeSymtabs();
        return AccelLateBindVerdict::kSysKcIoFailed;
    }
    bzero(sc, sizeof(*sc));
    SymbolQuery *accQ = sc->accQ;
    SymbolQuery *gfxQ = sc->gfxQ;
    uint32_t accQCount = 0u;
    uint32_t gfxQCount = 0u;
    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        const AccelClassSpec &sp = kAccel15ClassSpecs[c];
        SymbolQuery *dst = (sp.owner == kOwnerIOAccel2) ? (accQ + accQCount) : (gfxQ + gfxQCount);
        dst[0] = { sp.parentMetaSym,   0ULL, false };
        dst[1] = { sp.parentVtableSym, 0ULL, false };
        dst[2] = { sp.parentC2Sym,     0ULL, false };
        dst[3] = { sp.parentD2Sym,     0ULL, false };
        if (sp.owner == kOwnerIOAccel2) accQCount += 4u;
        else gfxQCount += 4u;
    }
    const uint32_t initCfgIdx = accQCount++;
    accQ[initCfgIdx] = { kSymInitConfigStructure, 0ULL, false };
    const uint32_t taskInitIdx = accQCount++;
    accQ[taskInitIdx] = { kSymIOAccelTaskInit, 0ULL, false };
    const uint32_t fbHandleEvIdx = gfxQCount++;
    gfxQ[fbHandleEvIdx] = { kSymIOFramebufferHandleEvent, 0ULL, false };

    const bool symsOk =
        resolve_symtab_queries(accNl, accDiskMeta.nsyms, accStr, accDiskMeta.strsize, accQ, accQCount) &&
        resolve_symtab_queries(gfxNl, gfxDiskMeta.nsyms, gfxStr, gfxDiskMeta.strsize, gfxQ, gfxQCount);
    if (!symsOk) {
        freeSymtabs();
        IOFree(sc, sizeof(*sc));
        return AccelLateBindVerdict::kSymbolResolutionFailed;
    }

    // IOReport channels on IOAccelStatistics2 are strictly optional: never fail BootKC bind
    // if addChannel/setChannelValue symbols or prologues are absent.
    SymbolQuery statsOptQ[2] = {
        { kSymIOAccelStatsAddChannel,      0ULL, false },
        { kSymIOAccelStatsSetChannelValue, 0ULL, false },
    };
    const bool ioreportBootOn = ioreport_killswitch_allows();
    const bool statsSymsOk = ioreportBootOn &&
        resolve_symtab_queries(accNl, accDiskMeta.nsyms, accStr, accDiskMeta.strsize, statsOptQ, 2u);

    // Optional native diagnostic/accounting/VRR non-virtual helpers: resolve independently
    // and check prologues so absent symbols degrade cleanly without failing BootKC bind.
    SymbolQuery optRestartQ[1] = { { kSymIOGraphicsAccelReportRestart, 0ULL, false } };
    SymbolQuery optAllocQ[1]   = { { kSymIOAccelAllocInfoDeclareSysMem, 0ULL, false } };
    SymbolQuery optVrrQ[1]     = { { kSymIOAccelDisplayPipeReportVRR, 0ULL, false } };
    const bool restartSymOk = resolve_symtab_queries(accNl, accDiskMeta.nsyms, accStr, accDiskMeta.strsize, optRestartQ, 1u);
    const bool allocSymOk   = resolve_symtab_queries(accNl, accDiskMeta.nsyms, accStr, accDiskMeta.strsize, optAllocQ, 1u);
    const bool vrrSymOk     = resolve_symtab_queries(accNl, accDiskMeta.nsyms, accStr, accDiskMeta.strsize, optVrrQ, 1u);

    // Gate 1A: Dual-anchor KASLR slide proof across IOAcceleratorFamily2 and IOGraphicsFamily.
    const uint64_t liveAccAnchor = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gLate.classes[0].parentMeta));
    const uint64_t liveGfxAnchor = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(gLate.classes[kAccelClassCount - 1u].parentMeta));
    uint64_t slide = 0ULL;
    const bool slideOk = verify_dual_anchor_slide(liveGfxAnchor, gfxQ[0].diskAddr,
                                                  liveAccAnchor, accQ[0].diskAddr, slide);

    // Gate 1B: Verify live LC_UUID in kernel memory matches on-disk SysKC for both families.
    bool uuidOk = false;
    if (slideOk) {
        const uint64_t liveAccHdrAddr = accSlice.vmaddr + slide;
        const uint64_t liveGfxHdrAddr = gfxSlice.vmaddr + slide;
        if (liveAccHdrAddr >= kKernelCanonicalMin && liveGfxHdrAddr >= kKernelCanonicalMin) {
            SubimageMeta liveAccMeta {}, liveGfxMeta {};
            const uint8_t *liveAccHdr = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(liveAccHdrAddr));
            const uint8_t *liveGfxHdr = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(liveGfxHdrAddr));
            uuidOk = parse_subimage_meta(liveAccHdr, 4096u, 0ULL, false, liveAccMeta) &&
                     parse_subimage_meta(liveGfxHdr, 4096u, 0ULL, false, liveGfxMeta) &&
                     verify_live_uuid(accDiskMeta.uuid, liveAccMeta.uuid) &&
                     verify_live_uuid(gfxDiskMeta.uuid, liveGfxMeta.uuid);
        }
    }

    const uint64_t accTextLo = accDiskMeta.textVmAddr + slide;
    const uint64_t accTextHi = accTextLo + accDiskMeta.textVmSize;
    const uint64_t gfxTextLo = gfxDiskMeta.textVmAddr + slide;
    const uint64_t gfxTextHi = gfxTextLo + gfxDiskMeta.textVmSize;

    NonVirtualFnCheck initCfgFn {};
    NonVirtualFnCheck taskInitFn {};
    NonVirtualFnCheck statsAddFn {};
    NonVirtualFnCheck statsSetFn {};
    NonVirtualFnCheck reportRestartFn {};
    NonVirtualFnCheck allocDeclareFn {};
    NonVirtualFnCheck pipeVrrFn {};
    NonVirtualFnCheck fbHandleEvFn {};
    if (slideOk && uuidOk) {
        initCfgFn.liveAddr    = accQ[initCfgIdx].diskAddr + slide;
        taskInitFn.liveAddr   = accQ[taskInitIdx].diskAddr + slide;
        fbHandleEvFn.liveAddr = gfxQ[fbHandleEvIdx].diskAddr + slide;
        if (initCfgFn.liveAddr >= accTextLo && initCfgFn.liveAddr + 8ULL <= accTextHi) {
            memcpy(initCfgFn.prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(initCfgFn.liveAddr)), 8u);
        }
        if (taskInitFn.liveAddr >= accTextLo && taskInitFn.liveAddr + 8ULL <= accTextHi) {
            memcpy(taskInitFn.prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(taskInitFn.liveAddr)), 8u);
        }
        if (statsSymsOk) {
            statsAddFn.liveAddr = statsOptQ[0].diskAddr + slide;
            statsSetFn.liveAddr = statsOptQ[1].diskAddr + slide;
            if (statsAddFn.liveAddr >= accTextLo && statsAddFn.liveAddr + 8ULL <= accTextHi) {
                memcpy(statsAddFn.prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(statsAddFn.liveAddr)), 8u);
            }
            if (statsSetFn.liveAddr >= accTextLo && statsSetFn.liveAddr + 8ULL <= accTextHi) {
                memcpy(statsSetFn.prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(statsSetFn.liveAddr)), 8u);
            }
        }
        if (restartSymOk) {
            reportRestartFn.liveAddr = optRestartQ[0].diskAddr + slide;
            if (reportRestartFn.liveAddr >= accTextLo && reportRestartFn.liveAddr + 8ULL <= accTextHi) {
                memcpy(reportRestartFn.prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(reportRestartFn.liveAddr)), 8u);
            }
        }
        if (allocSymOk) {
            allocDeclareFn.liveAddr = optAllocQ[0].diskAddr + slide;
            if (allocDeclareFn.liveAddr >= accTextLo && allocDeclareFn.liveAddr + 8ULL <= accTextHi) {
                memcpy(allocDeclareFn.prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(allocDeclareFn.liveAddr)), 8u);
            }
        }
        if (vrrSymOk) {
            pipeVrrFn.liveAddr = optVrrQ[0].diskAddr + slide;
            if (pipeVrrFn.liveAddr >= accTextLo && pipeVrrFn.liveAddr + 8ULL <= accTextHi) {
                memcpy(pipeVrrFn.prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(pipeVrrFn.liveAddr)), 8u);
            }
        }
        if (fbHandleEvFn.liveAddr >= gfxTextLo && fbHandleEvFn.liveAddr + 8ULL <= gfxTextHi) {
            memcpy(fbHandleEvFn.prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(fbHandleEvFn.liveAddr)), 8u);
        }
    }

    ObservedClassBinding *bindings = sc->bindings;
    uint32_t accCursor = 0u;
    uint32_t gfxCursor = 0u;
    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        const AccelClassSpec &sp = kAccel15ClassSpecs[c];
        const SymbolQuery *sq = (sp.owner == kOwnerIOAccel2) ? (accQ + accCursor) : (gfxQ + gfxCursor);
        if (sp.owner == kOwnerIOAccel2) accCursor += 4u;
        else gfxCursor += 4u;

        const uint64_t tLo = (sp.owner == kOwnerIOAccel2) ? accTextLo : gfxTextLo;
        const uint64_t tHi = (sp.owner == kOwnerIOAccel2) ? accTextHi : gfxTextHi;

        ObservedClassBinding &b = bindings[c];
        b.liveClassSize = gLate.classes[c].parentMeta->getClassSize();
        b.synthVtWithHdr = gLate.classes[c].leafVt;
        b.synthCapPtrs = kMaxClassSlots + kVtableHeaderPtrs + 1u;
        if (slideOk && uuidOk) {
            b.liveVtWithHdr = reinterpret_cast<const uintptr_t *>(static_cast<uintptr_t>(sq[1].diskAddr + slide));
            b.c2Addr = sq[2].diskAddr + slide;
            b.d2Addr = sq[3].diskAddr + slide;
            if (b.c2Addr >= tLo && b.c2Addr + 8ULL <= tHi) {
                memcpy(b.c2Prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(b.c2Addr)), 8u);
            }
            if (b.d2Addr >= tLo && b.d2Addr + 8ULL <= tHi) {
                memcpy(b.d2Prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(b.d2Addr)), 8u);
            }
        }
    }

    AccelResolvedLayout &resolvedLayout = sc->resolvedLayout;
    const AccelLateBindVerdict layV = resolve_15_class_layout(bindings, /*allowDynamicDiscovery=*/(slideOk && uuidOk), resolvedLayout);
    if (layV != AccelLateBindVerdict::kOk) {
        freeSymtabs();
        IOFree(sc, sizeof(*sc));
        gLate.armed = false;
        IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED layout resolution (%s)\n", verdict_name(layV));
        return layV;
    }
    if (!valid_prologue(fbHandleEvFn.prologue, fbHandleEvFn.liveAddr, gfxTextLo, gfxTextHi)) {
        freeSymtabs();
        IOFree(sc, sizeof(*sc));
        gLate.armed = false;
        IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED IOFramebuffer::handleEvent prologue\n");
        return AccelLateBindVerdict::kNonVirtualPrologueInvalid;
    }
    const bool ioreportPrologueOk = statsSymsOk &&
        valid_prologue(statsAddFn.prologue, statsAddFn.liveAddr, accTextLo, accTextHi) &&
        valid_prologue(statsSetFn.prologue, statsSetFn.liveAddr, accTextLo, accTextHi);
    if (ioreportBootOn && !ioreportPrologueOk) {
        IOLog("garnetaccel: bootkc-latebind IOReport unavailable (optional stats symbols/prologues absent)\n");
    }

    uint8_t initCfgCode[kInitConfigScanBytes] {};
    size_t initCfgScanLen = 0u;
    if (initCfgFn.liveAddr >= accTextLo && initCfgFn.liveAddr < accTextHi) {
        const uint64_t avail = accTextHi - initCfgFn.liveAddr;
        initCfgScanLen = (avail < kInitConfigScanBytes) ? static_cast<size_t>(avail) : kInitConfigScanBytes;
        memcpy(initCfgCode, reinterpret_cast<const void *>(static_cast<uintptr_t>(initCfgFn.liveAddr)), initCfgScanLen);
    }
    uint32_t derivedCfgOff = 0u;
    const bool hasDerivedCfgOff = derive_config_offset_from_code(initCfgCode, initCfgScanLen, derivedCfgOff);
    AccelConfigOffsetEvidence cfgEvidence {};
    cfgEvidence.hasTable   = (!resolvedLayout.fromDynamicDiscovery && resolvedLayout.hasMatchedBuild);
    cfgEvidence.tableOff   = cfgEvidence.hasTable ? kIOAccelConfigOffset : 0u;
    cfgEvidence.hasDerived = hasDerivedCfgOff;
    cfgEvidence.derivedOff = derivedCfgOff;
    if (reconcile_accel_config_offset(cfgEvidence,
                                      resolvedLayout.classes[kClsAccelerator].parentSize,
                                      resolvedLayout.fromDynamicDiscovery) != ConfigOffsetDecision::kOk) {
        freeSymtabs();
        IOFree(sc, sizeof(*sc));
        gLate.armed = false;
        IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED IOAccelConfig offset mismatch "
              "(dynamic=%u hasTable=%u tableOff=%#x hasDerived=%u derivedOff=%#x parentSize=%#x)\n",
              resolvedLayout.fromDynamicDiscovery ? 1u : 0u,
              cfgEvidence.hasTable ? 1u : 0u, cfgEvidence.tableOff,
              cfgEvidence.hasDerived ? 1u : 0u, cfgEvidence.derivedOff,
              resolvedLayout.classes[kClsAccelerator].parentSize);
        return AccelLateBindVerdict::kLayoutMismatch;
    }

    uintptr_t pureVirtAddr = 0u;
    const bool pureAddrOk = find_unique_pure_virtual_addr(
        bindings[kClsAccelerator].liveVtWithHdr,
        resolvedLayout.classes[kClsAccelerator].nSlots,
        accTextLo, accTextHi,
        kAccel15ClassSpecs[kClsAccelerator].expectedPureSlots,
        pureVirtAddr);
    const bool ovrOk = pureAddrOk && populate_15_class_overrides(
        accNl, accDiskMeta.nsyms, accStr, accDiskMeta.strsize,
        gfxNl, gfxDiskMeta.nsyms, gfxStr, gfxDiskMeta.strsize,
        slide, pureVirtAddr, resolvedLayout, bindings,
        &sc->overrides, sc->resolvedSlots, ioreportPrologueOk);
    freeSymtabs();
    if (!ovrOk) {
        IOFree(sc, sizeof(*sc));
        gLate.armed = false;
        IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED pure/override slot resolution\n");
        return AccelLateBindVerdict::kVtablePureMismatch;
    }

    uintptr_t ownLo = 0u, ownHi = 0u;
    (void)garnetaccel::text_window(reinterpret_cast<uintptr_t>(&try_latebind_bootkc_once),
                                   static_cast<uintptr_t>(kmod_info.address),
                                   static_cast<uintptr_t>(kmod_info.size),
                                   &ownLo, &ownHi);

    const AccelLateBindReport rep = verify_and_synthesize_all_15_classes_for_layout(
        slideOk, uuidOk,
        accTextLo, accTextHi,
        gfxTextLo, gfxTextHi,
        initCfgFn, taskInitFn,
        bindings, resolvedLayout,
        ownLo, ownHi,
        pureVirtAddr);

    bool gateReady = false;
    AccelLateBindVerdict verdict = AccelLateBindVerdict::kGateCompareFailed;
    if (!arm_latebind_from_report(rep, gateReady, verdict) || !gateReady) {
        IOFree(sc, sizeof(*sc));
        gLate.armed = false;
        IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED (%s, class=%u, slot=%u)\n",
              verdict_name(verdict), rep.failingClassIdx, rep.failingSlot);
        return verdict;
    }

    gLate.totalSlots      = resolvedLayout.totalSlots;
    gLate.initConfigFn         = reinterpret_cast<InitConfigFn>(static_cast<uintptr_t>(initCfgFn.liveAddr));
    gLate.taskInitFn           = reinterpret_cast<TaskInitFn>(static_cast<uintptr_t>(taskInitFn.liveAddr));
    gLate.fbHandleEventFn      = reinterpret_cast<FbHandleEventFn>(static_cast<uintptr_t>(fbHandleEvFn.liveAddr));
    gLate.ioreportAvailable    = ioreportPrologueOk && sc->resolvedSlots.ioreportAvailable;
    gLate.statsAddChannelFn    = gLate.ioreportAvailable
                                     ? reinterpret_cast<StatsAddChannelFn>(static_cast<uintptr_t>(statsAddFn.liveAddr))
                                     : nullptr;
    gLate.statsSetChannelValFn = gLate.ioreportAvailable
                                     ? reinterpret_cast<StatsSetChannelValFn>(static_cast<uintptr_t>(statsSetFn.liveAddr))
                                     : nullptr;
    gLate.reportGpuRestartFn   = (restartSymOk && valid_prologue(reportRestartFn.prologue, reportRestartFn.liveAddr, accTextLo, accTextHi))
                                     ? reinterpret_cast<ReportGpuRestartFn>(static_cast<uintptr_t>(reportRestartFn.liveAddr))
                                     : nullptr;
    gLate.allocDeclareSysMemFn = (allocSymOk && valid_prologue(allocDeclareFn.prologue, allocDeclareFn.liveAddr, accTextLo, accTextHi))
                                     ? reinterpret_cast<AllocDeclareSysMemFn>(static_cast<uintptr_t>(allocDeclareFn.liveAddr))
                                     : nullptr;
    gLate.pipeReportVrrFn      = (vrrSymOk && valid_prologue(pipeVrrFn.prologue, pipeVrrFn.liveAddr, accTextLo, accTextHi))
                                     ? reinterpret_cast<PipeReportVrrFn>(static_cast<uintptr_t>(pipeVrrFn.liveAddr))
                                     : nullptr;
    gLate.slots           = sc->resolvedSlots;
    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        const uint32_t pSz = resolvedLayout.classes[c].parentSize;
        const uint32_t exBytes = extra_bytes_for_class(c);
        const uint32_t exOff = (pSz + 15u) & ~15u;
        gLate.classes[c].parentVt      = bindings[c].liveVtWithHdr;
        gLate.classes[c].parentC2      = reinterpret_cast<ParentC2Fn>(static_cast<uintptr_t>(bindings[c].c2Addr));
        gLate.classes[c].parentD2      = reinterpret_cast<ParentD2Fn>(static_cast<uintptr_t>(bindings[c].d2Addr));
        gLate.classes[c].parentSize    = pSz;
        gLate.classes[c].extraOff      = exOff;
        gLate.classes[c].instanceBytes = (exBytes != 0u) ? (exOff + exBytes) : pSz;
        gLate.classes[c].nSlots        = resolvedLayout.classes[c].nSlots;
    }

    if (!gLate.classesRegistered) {
        const garnet_kext_lock::Guard kextLock;
        if (!kextLock.held()) IOLog("garnetaccel: bootkc-latebind kext lock not found; registering classes without it\n");
        void *modHandle = OSMetaClass::preModLoad("org.garnet.accel");
        if (!modHandle) {
            IOFree(sc, sizeof(*sc));
            gLate.armed = false;
            IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED preModLoad(org.garnet.accel)\n");
            return AccelLateBindVerdict::kMetaClassRegFailed;
        }
        for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
            LateClassSlot &cs = gLate.classes[c];
            cs.leafMeta = new (cs.metaBuf) AccelLateMetaClass(
                kAccel15ClassSpecs[c].leafName,
                cs.parentMeta,
                static_cast<unsigned int>(cs.instanceBytes),
                c,
                &late_alloc_instance);
        }
        const OSReturn postKr = OSMetaClass::postModLoad(modHandle);
        if (postKr != kOSReturnSuccess) {
            for (uint32_t c = 0u; c < kAccelClassCount; ++c) gLate.classes[c].leafMeta = nullptr;
            IOFree(sc, sizeof(*sc));
            gLate.armed = false;
            IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED postModLoad -> %#x\n", static_cast<unsigned>(postKr));
            return AccelLateBindVerdict::kMetaClassRegFailed;
        }
        gLate.classesRegistered = true;
    }
    __atomic_store_n(&gLate.armed, true, __ATOMIC_RELEASE);

    if (resolvedLayout.fromDynamicDiscovery) {
        IOLog("garnetaccel: bootkc-latebind ARMED (%u classes / %u slots verified, mode=dynamic-kc)\n",
              rep.classesVerified, rep.totalSlotsChecked);
    } else if (resolvedLayout.hasMatchedBuild) {
        IOLog("garnetaccel: bootkc-latebind ARMED (%u classes / %u slots verified, mode=%u%c%u)\n",
              rep.classesVerified, rep.totalSlotsChecked,
              resolvedLayout.matchedBuild.major,
              resolvedLayout.matchedBuild.train,
              resolvedLayout.matchedBuild.minor);
    } else {
        IOLog("garnetaccel: bootkc-latebind ARMED (%u classes / %u slots verified, mode=verified)\n",
              rep.classesVerified, rep.totalSlotsChecked);
    }
    IOFree(sc, sizeof(*sc));
    return AccelLateBindVerdict::kOk;
}

void accel_latebind_worker(void *, wait_result_t) {
    const uint64_t tStartNs = accel_lb_now_ns();
    uint32_t lastDemandMs = 0u;
    bool firstIter = true;
    bool prevGfxResident = (lookup_metaclass("IOFramebuffer") != nullptr);
    AccelLateBindVerdict finalV = AccelLateBindVerdict::kTimedOut;

    for (;;) {
        if (__atomic_load_n(&gLate.stopping, __ATOMIC_ACQUIRE) != 0u) {
            finalV = AccelLateBindVerdict::kTimedOut;
            break;
        }
        const uint32_t elapsed = accel_lb_elapsed_ms(tStartNs);
        if (firstIter) {
            firstIter = false;
            if (!lookup_metaclass("IOFramebuffer")) (void)OSKextLoadKextWithIdentifier(kIOGraphicsBundleID);
            if (!lookup_metaclass("IOGraphicsAccelerator2")) (void)OSKextLoadKextWithIdentifier(kIOAccel2BundleID);
            lastDemandMs = elapsed;
        }
        const bool gfxNow = (lookup_metaclass("IOFramebuffer") != nullptr);
        const bool accNow = (lookup_metaclass("IOGraphicsAccelerator2") != nullptr);
        const bool gfxJustArrived = (!prevGfxResident && gfxNow && !accNow);
        prevGfxResident = gfxNow;

        AccelLateBindVerdict attemptV = AccelLateBindVerdict::kSymbolResolutionFailed;
        if (all_parent_metaclasses_resident()) {
            IOLockLock(gLate.lock);
            if (!gLate.armed && __atomic_load_n(&gLate.stopping, __ATOMIC_ACQUIRE) == 0u) {
                attemptV = try_latebind_bootkc_once(/*requestDemandLoad=*/false);
                if (attemptV == AccelLateBindVerdict::kOk) gLate.verdict = attemptV;
            } else if (gLate.armed) {
                attemptV = AccelLateBindVerdict::kOk;
            }
            IOLockUnlock(gLate.lock);
        }

        const AccelRetryDecision dec = evaluate_retry_step(attemptV, elapsed, lastDemandMs, gfxJustArrived);
        if (dec.action == AccelRetryAction::kDone ||
            dec.action == AccelRetryAction::kFailClosed ||
            dec.action == AccelRetryAction::kTimeout) {
            finalV = dec.terminalVerdict;
            break;
        }

        if (dec.requestDemandLoad) {
            if (!gfxNow) (void)OSKextLoadKextWithIdentifier(kIOGraphicsBundleID);
            if (!accNow) (void)OSKextLoadKextWithIdentifier(kIOAccel2BundleID);
            lastDemandMs = elapsed;
        }

        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(dec.sleepMs, kMillisecondScale, &deadline);
        IOLockLock(gLate.lock);
        if (__atomic_load_n(&gLate.stopping, __ATOMIC_ACQUIRE) == 0u) {
            (void)IOLockSleepDeadline(gLate.lock, &gLate.wakeEvent, deadline, THREAD_UNINT);
        }
        IOLockUnlock(gLate.lock);
    }

    if (finalV == AccelLateBindVerdict::kOk &&
        __atomic_load_n(&gLate.stopping, __ATOMIC_ACQUIRE) == 0u) {
        publish_deferred_accel_personalities();
    }

    IOLockLock(gLate.lock);
    gLate.verdict = finalV;
    gLate.workerRunning = 0u;
    IOLockWakeup(gLate.lock, &gLate.doneEvent, false);
    IOLockUnlock(gLate.lock);

    if (finalV != AccelLateBindVerdict::kOk &&
        __atomic_load_n(&gLate.stopping, __ATOMIC_ACQUIRE) == 0u) {
        IOLog("garnetaccel: bootkc-latebind FAIL-CLOSED (%s, wait_ms=%u)\n",
              verdict_name(finalV), accel_lb_elapsed_ms(tStartNs));
    }
}

} // anonymous namespace

bool init_latebind_bootkc() {
    if (!bootkc_optin_allows()) {
        gLate.armed = false;
        gLate.verdict = AccelLateBindVerdict::kDisabled;
        IOLog("garnetaccel: bootkc-latebind disabled by boot-arg kill switch\n");
        return false;
    }

    ensure_accel_lb_lock();
    if (!gLate.lock) {
        gLate.armed = false;
        gLate.verdict = AccelLateBindVerdict::kSysKcIoFailed;
        return false;
    }

    // Never invoke OSKextLoadKextWithIdentifier, OSMetaClass::preModLoad/postModLoad,
    // or gIOCatalogue->addDrivers synchronously inside kmod_info.start (_realmain),
    // because XNU's OSKext::load holds sKextLock across kmod_info.start.
    IOLockLock(gLate.lock);
    __atomic_store_n(&gLate.stopping, 0u, __ATOMIC_RELEASE);
    gLate.armed = false;
    gLate.verdict = AccelLateBindVerdict::kWaitingSysKC;
    gLate.workerRunning = 1u;
    IOLockUnlock(gLate.lock);

    thread_t th = nullptr;
    if (kernel_thread_start(&accel_latebind_worker, nullptr, &th) != KERN_SUCCESS) {
        IOLockLock(gLate.lock);
        gLate.verdict = AccelLateBindVerdict::kSymbolResolutionFailed;
        gLate.workerRunning = 0u;
        IOLockWakeup(gLate.lock, &gLate.doneEvent, false);
        IOLockUnlock(gLate.lock);
        return false;
    }
    thread_deallocate(th);
    return true;
}

void shutdown_latebind_bootkc() {
    __atomic_store_n(&gLate.stopping, 1u, __ATOMIC_RELEASE);
    if (!gLate.lock) {
        gLate.armed = false;
        return;
    }
    IOLockLock(gLate.lock);
    IOLockWakeup(gLate.lock, &gLate.wakeEvent, false);
    if (gLate.workerRunning != 0u) {
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(1500u, kMillisecondScale, &deadline);
        while (gLate.workerRunning != 0u) {
            if (IOLockSleepDeadline(gLate.lock, &gLate.doneEvent, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
                break;
            }
        }
    }
    gLate.armed = false;
    IOLockWakeup(gLate.lock, &gLate.doneEvent, false);
    IOLockUnlock(gLate.lock);
}

const char *latebind_status_name() {
    if (!gLate.lock) return verdict_name(gLate.verdict);
    IOLockLock(gLate.lock);
    const AccelLateBindVerdict v = gLate.verdict;
    IOLockUnlock(gLate.lock);
    return verdict_name(v);
}

} // namespace garnetaccel_latebind

extern "C" kern_return_t garnetaccel_bootkc_start(void) {
    (void)garnetaccel_latebind::init_latebind_bootkc();
    return KERN_SUCCESS;
}

extern "C" kern_return_t garnetaccel_bootkc_stop(void) {
    garnetaccel_latebind::shutdown_latebind_bootkc();
    return KERN_SUCCESS;
}

#endif // GARNET_BOOTKC_LATEBIND
