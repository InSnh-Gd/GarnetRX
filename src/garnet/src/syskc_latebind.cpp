//
//  syskc_latebind.cpp — Kernel SystemKernelExtensions.kc late-binder for
//  BootKC-injected Garnet.kext (gated behind GARNET_BOOTKC_LATEBIND=1 / garnet-bootkc=1).
//
//  Uses strictly BootKC-exported KPIs: OSMetaClass, OSKextLoadKextWithIdentifier,
//  vnode_open/vn_rdwr, OSObject::operator new/delete.
//
#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

#include "syskc_latebind.hpp"
#include "syskc_latebind_pure.h"
#include "GarnetDriver.hpp"
#include "GarnetPciIds.h"
#include "GarnetPrimaryFramebuffer.hpp"
#include "webkit_mmap_hook.hpp"
#include "dcn/GarnetDisplayDdc.hpp"
#include "amd/rdna4_log.h"

#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>

extern "C" {
extern kmod_info_t kmod_info;
void *garnet_osobject_new(size_t size) __asm__("__ZN8OSObjectnwEm");
void  garnet_osobject_delete(void *ptr, size_t size) __asm__("__ZN8OSObjectdlEPvm");
void  garnet_ioservice_d2(void *self) __asm__("__ZN9IOServiceD2Ev");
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

extern "C" const uintptr_t _ZTV9IOService[];

namespace garnet_latebind {

namespace {

using ParentC2Fn             = void (*)(void *self, const OSMetaClass *meta);
using ParentD2Fn             = void (*)(void *self);
using HandleEventFn          = IOReturn (*)(void *self, int event, void *info);
using FbStartFn              = bool (*)(void *self, IOService *provider);
using FbStopFn               = void (*)(void *self, IOService *provider);
using FbFreeFn               = void (*)(void *self);
using FbMessageFn            = IOReturn (*)(void *self, uint32_t type, IOService *provider, void *argument);
using FbSetPropsFn           = IOReturn (*)(void *self, OSObject *properties);
using FbValidateTimingFn     = IOReturn (*)(void *self, void *description, uint64_t descripSize);
using FbSetDetailedTimingsFn = IOReturn (*)(void *self, OSArray *array);
using FbSetAttrFn            = IOReturn (*)(void *self, uint32_t attribute, uintptr_t value);
using FbGetAttrFn            = IOReturn (*)(void *self, uint32_t attribute, uintptr_t *value);
using FbSetAttrConnFn        = IOReturn (*)(void *self, int32_t connectIndex, uint32_t attribute, uintptr_t value);
using FbGetAttrConnFn        = IOReturn (*)(void *self, int32_t connectIndex, uint32_t attribute, uintptr_t *value);
using I2cRegisterFn          = bool (*)(void *self, uint64_t id);
using I2cStopFn              = void (*)(void *self, IOService *provider);
using ParamStopFn            = void (*)(void *self, IOService *provider);
using DisplayAddParamFn      = bool (*)(OSDictionary *params, const OSSymbol *paramName,
                                        int32_t minVal, int32_t maxVal);
using DisplaySetParamFn      = bool (*)(OSDictionary *params, const OSSymbol *paramName,
                                        int32_t value);

constexpr size_t   kHdrReadCap      = 256u * 1024u;
constexpr size_t   kSubHdrReadLen   = 16384u;
constexpr uint32_t kVtStoragePtrs   = kMaxVtableSlots + kVtableHeaderPtrs + 1u;
constexpr uint32_t kDisplayKeyCount = static_cast<uint32_t>(DisplayKeyId::kCount);

struct LateI2CExtra {
    uint32_t headIndex;
    uint8_t  isDp;
    uint8_t  pad[3];
    uint64_t interfaceId;
};

struct LateParamHandlerExtra {
    uint32_t headIndex;
    uint32_t pad;
};

class LateMetaClass final : public OSMetaClass {
public:
    using AllocFn = OSObject *(*)(const OSMetaClass *meta);

    static void *operator new(size_t, void *p) noexcept { return p; }
    using OSMetaClass::operator delete;

    LateMetaClass(const char *name, const OSMetaClass *superMeta,
                  unsigned int size, AllocFn allocFn)
        : OSMetaClass(name, superMeta, size), fAlloc(allocFn) {}

    OSObject *alloc() const override {
        return fAlloc ? fAlloc(this) : nullptr;
    }

private:
    AllocFn fAlloc;
};

const OSMetaClass *lookup_metaclass(const char *name) {
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(name);
    if (!sym) return nullptr;
    const OSMetaClass *mc = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return mc;
}

struct LateBindState {
    IOLock            *lock                 { nullptr };
    bool               attempted            { false };
    bool               armed                { false };
    bool               ddcSupported         { false };
    bool               compiledLateBind     { false };
    uint32_t           personalityPublished { 0u };
    uint32_t           holdReleased         { 0u };
    BootFbHoldTracker  holdTracker          {};
    uint32_t           workerRunning        { 0u };
    uint32_t           stopping             { 0u };
    int                wakeEvent            { 0 };
    int                doneEvent            { 0 };
    LateBindStatus     status               { LateBindStatus::kDisabled };
    uint64_t           slide                { 0ULL };

    uint32_t           fbParentClassSize    { 0u };
    uint32_t           fbInstanceBytes      { 0u };
    uint32_t           fbNSlots             { 0u };
    uint16_t           fbConvertCursorSlot  { kInvalidVtableSlot };
    bool               hasFbConvertCursorSlot { false };
    PrimaryFbSlotMap   fbSlots              {};
    const OSMetaClass *fbParentMeta         { nullptr };
    const uintptr_t   *fbParentVt           { nullptr };
    ParentC2Fn         fbParentC2           { nullptr };
    ParentD2Fn         fbParentD2           { nullptr };
    HandleEventFn      fbHandleEvent        { nullptr };
    uintptr_t          fbLeafVt[kVtStoragePtrs] {};
    alignas(LateMetaClass) uint8_t fbMetaStorage[sizeof(LateMetaClass)] {};
    LateMetaClass     *fbLeafMeta           { nullptr };

    uint32_t           i2cParentClassSize   { 0u };
    uint32_t           i2cExtraOffset       { 0u };
    uint32_t           i2cInstanceBytes     { 0u };
    IOI2CResolvedLayout i2cSlots            {};
    const OSMetaClass *i2cParentMeta        { nullptr };
    const uintptr_t   *i2cParentVt          { nullptr };
    ParentC2Fn         i2cParentC2          { nullptr };
    ParentD2Fn         i2cParentD2          { nullptr };
    I2cRegisterFn      i2cRegisterFn        { nullptr };
    uintptr_t          i2cLeafVt[kVtStoragePtrs] {};
    alignas(LateMetaClass) uint8_t i2cMetaStorage[sizeof(LateMetaClass)] {};
    LateMetaClass     *i2cLeafMeta          { nullptr };

    uint32_t                             paramParentClassSize { 0u };
    uint32_t                             paramExtraOffset     { 0u };
    uint32_t                             paramInstanceBytes   { 0u };
    IODisplayParamHandlerResolvedLayout  paramSlots           {};
    const OSMetaClass                   *paramParentMeta      { nullptr };
    const uintptr_t                     *paramParentVt        { nullptr };
    ParentC2Fn                           paramParentC2        { nullptr };
    ParentD2Fn                           paramParentD2        { nullptr };
    DisplayAddParamFn                    dispAddParamFn       { nullptr };
    DisplaySetParamFn                    dispSetParamFn       { nullptr };
    const OSSymbol * const              *displayKeyPtrs[kDisplayKeyCount] {};
    uintptr_t                            paramLeafVt[kVtStoragePtrs] {};
    alignas(LateMetaClass) uint8_t       paramMetaStorage[sizeof(LateMetaClass)] {};
    LateMetaClass                       *paramLeafMeta        { nullptr };
};

LateBindState gState {};

uint64_t lb_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

uint32_t lb_elapsed_ms(uint64_t startNs) {
    const uint64_t cur = lb_now_ns();
    return (cur >= startNs) ? static_cast<uint32_t>((cur - startNs) / 1000000ull) : 0u;
}

void ensure_lb_lock() {
    if (gState.lock) return;
    IOLock *l = IOLockAlloc();
    if (l && !OSCompareAndSwapPtr(nullptr, l, &gState.lock)) IOLockFree(l);
}

LateI2CExtra *late_i2c_extra(void *self) {
    return reinterpret_cast<LateI2CExtra *>(static_cast<uint8_t *>(self) + gState.i2cExtraOffset);
}

LateParamHandlerExtra *late_param_extra(void *self) {
    return reinterpret_cast<LateParamHandlerExtra *>(static_cast<uint8_t *>(self) + gState.paramExtraOffset);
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

// OSObject::free() decrements instanceDestructed() before `delete this` (D0 -> D1).
void late_fb_d1(void *self) {
    if (gState.fbParentD2) gState.fbParentD2(self);
}
void late_fb_d0(void *self) {
    late_fb_d1(self);
    garnet_osobject_delete(self, gState.fbInstanceBytes);
}
const OSMetaClass *late_fb_get_metaclass(const void *) { return gState.fbLeafMeta; }
void late_fb_free(AMDGarnetPrimaryFramebuffer *self) { self->AMDGarnetPrimaryFramebuffer::free(); }
IOReturn late_fb_set_properties(AMDGarnetPrimaryFramebuffer *self, OSObject *p) { return self->AMDGarnetPrimaryFramebuffer::setProperties(p); }
IOService *late_fb_probe(AMDGarnetPrimaryFramebuffer *self, IOService *p, SInt32 *s) { return self->AMDGarnetPrimaryFramebuffer::probe(p, s); }
bool late_fb_start(AMDGarnetPrimaryFramebuffer *self, IOService *p) { return self->AMDGarnetPrimaryFramebuffer::start(p); }
void late_fb_stop(AMDGarnetPrimaryFramebuffer *self, IOService *p) { self->AMDGarnetPrimaryFramebuffer::stop(p); }
IOReturn late_fb_message(AMDGarnetPrimaryFramebuffer *self, UInt32 t, IOService *p, void *a) { return self->AMDGarnetPrimaryFramebuffer::message(t, p, a); }
IOReturn late_fb_do_i2c_request(AMDGarnetPrimaryFramebuffer *self, UInt32 b, IOI2CBusTiming *t, IOI2CRequest *r) { return self->AMDGarnetPrimaryFramebuffer::doI2CRequest(b, t, r); }
IOReturn late_fb_set_gamma5(AMDGarnetPrimaryFramebuffer *self, UInt32 cc, UInt32 dc, UInt32 dw, void *d, bool s) { return self->AMDGarnetPrimaryFramebuffer::setGammaTable(cc, dc, dw, d, s); }
bool late_fb_is_console(AMDGarnetPrimaryFramebuffer *self) { return self->AMDGarnetPrimaryFramebuffer::isConsoleDevice(); }
IODeviceMemory *late_fb_get_aperture_range(AMDGarnetPrimaryFramebuffer *self, IOPixelAperture a) { return self->AMDGarnetPrimaryFramebuffer::getApertureRange(a); }
IODeviceMemory *late_fb_get_vram_range(AMDGarnetPrimaryFramebuffer *self) { return self->AMDGarnetPrimaryFramebuffer::getVRAMRange(); }
IOReturn late_fb_enable_controller(AMDGarnetPrimaryFramebuffer *self) { return self->AMDGarnetPrimaryFramebuffer::enableController(); }
const char *late_fb_get_pixel_formats(AMDGarnetPrimaryFramebuffer *self) { return self->AMDGarnetPrimaryFramebuffer::getPixelFormats(); }
IOItemCount late_fb_get_mode_count(AMDGarnetPrimaryFramebuffer *self) { return self->AMDGarnetPrimaryFramebuffer::getDisplayModeCount(); }
IOReturn late_fb_get_modes(AMDGarnetPrimaryFramebuffer *self, IODisplayModeID *m) { return self->AMDGarnetPrimaryFramebuffer::getDisplayModes(m); }
IOReturn late_fb_get_mode_info(AMDGarnetPrimaryFramebuffer *self, IODisplayModeID m, IODisplayModeInformation *i) { return self->AMDGarnetPrimaryFramebuffer::getInformationForDisplayMode(m, i); }
UInt64 late_fb_get_pixel_fmts_for_mode(AMDGarnetPrimaryFramebuffer *self, IODisplayModeID m, IOIndex d) { return self->AMDGarnetPrimaryFramebuffer::getPixelFormatsForDisplayMode(m, d); }
IOReturn late_fb_get_pixel_info(AMDGarnetPrimaryFramebuffer *self, IODisplayModeID m, IOIndex d, IOPixelAperture a, IOPixelInformation *pi) { return self->AMDGarnetPrimaryFramebuffer::getPixelInformation(m, d, a, pi); }
IOReturn late_fb_get_current_mode(AMDGarnetPrimaryFramebuffer *self, IODisplayModeID *m, IOIndex *d) { return self->AMDGarnetPrimaryFramebuffer::getCurrentDisplayMode(m, d); }
IOReturn late_fb_set_display_mode(AMDGarnetPrimaryFramebuffer *self, IODisplayModeID m, IOIndex d) { return self->AMDGarnetPrimaryFramebuffer::setDisplayMode(m, d); }
IOReturn late_fb_get_startup_mode(AMDGarnetPrimaryFramebuffer *self, IODisplayModeID *m, IOIndex *d) { return self->AMDGarnetPrimaryFramebuffer::getStartupDisplayMode(m, d); }
IOReturn late_fb_set_clut(AMDGarnetPrimaryFramebuffer *self, IOColorEntry *c, UInt32 idx, UInt32 n, IOOptionBits o) { return self->AMDGarnetPrimaryFramebuffer::setCLUTWithEntries(c, idx, n, o); }
IOReturn late_fb_set_gamma4(AMDGarnetPrimaryFramebuffer *self, UInt32 cc, UInt32 dc, UInt32 dw, void *d) { return self->AMDGarnetPrimaryFramebuffer::setGammaTable(cc, dc, dw, d); }
IOReturn late_fb_set_attr(AMDGarnetPrimaryFramebuffer *self, IOSelect a, uintptr_t v) { return self->AMDGarnetPrimaryFramebuffer::setAttribute(a, v); }
IOReturn late_fb_get_attr(AMDGarnetPrimaryFramebuffer *self, IOSelect a, uintptr_t *v) { return self->AMDGarnetPrimaryFramebuffer::getAttribute(a, v); }
IOReturn late_fb_get_timing_info(AMDGarnetPrimaryFramebuffer *self, IODisplayModeID m, IOTimingInformation *i) { return self->AMDGarnetPrimaryFramebuffer::getTimingInfoForDisplayMode(m, i); }
IOReturn late_fb_validate_timing(AMDGarnetPrimaryFramebuffer *self, void *d, IOByteCount sz) { return self->AMDGarnetPrimaryFramebuffer::validateDetailedTiming(d, sz); }
IOReturn late_fb_set_detailed_timings(AMDGarnetPrimaryFramebuffer *self, OSArray *a) { return self->AMDGarnetPrimaryFramebuffer::setDetailedTimings(a); }
IOItemCount late_fb_get_conn_count(AMDGarnetPrimaryFramebuffer *self) { return self->AMDGarnetPrimaryFramebuffer::getConnectionCount(); }
IOReturn late_fb_set_attr_conn(AMDGarnetPrimaryFramebuffer *self, IOIndex c, IOSelect a, uintptr_t v) { return self->AMDGarnetPrimaryFramebuffer::setAttributeForConnection(c, a, v); }
IOReturn late_fb_get_attr_conn(AMDGarnetPrimaryFramebuffer *self, IOIndex c, IOSelect a, uintptr_t *v) { return self->AMDGarnetPrimaryFramebuffer::getAttributeForConnection(c, a, v); }
IOReturn late_fb_set_cursor_image(AMDGarnetPrimaryFramebuffer *self, void *img) { return self->AMDGarnetPrimaryFramebuffer::setCursorImage(img); }
IOReturn late_fb_set_cursor_state(AMDGarnetPrimaryFramebuffer *self, SInt32 x, SInt32 y, bool v) { return self->AMDGarnetPrimaryFramebuffer::setCursorState(x, y, v); }
bool late_fb_has_ddc_connect(AMDGarnetPrimaryFramebuffer *self, IOIndex c) { return self->AMDGarnetPrimaryFramebuffer::hasDDCConnect(c); }
IOReturn late_fb_get_ddc_block(AMDGarnetPrimaryFramebuffer *self, IOIndex c, UInt32 bn, IOSelect bt, IOOptionBits o, UInt8 *d, IOByteCount *l) { return self->AMDGarnetPrimaryFramebuffer::getDDCBlock(c, bn, bt, o, d, l); }
IOReturn late_fb_register_irq(AMDGarnetPrimaryFramebuffer *self, IOSelect t, IOFBInterruptProc p, OSObject *tgt, void *r, void **ir) { return self->AMDGarnetPrimaryFramebuffer::registerForInterruptType(t, p, tgt, r, ir); }
IOReturn late_fb_unregister_irq(AMDGarnetPrimaryFramebuffer *self, void *ir) { return self->AMDGarnetPrimaryFramebuffer::unregisterInterrupt(ir); }
IOReturn late_fb_set_irq_state(AMDGarnetPrimaryFramebuffer *self, void *ir, UInt32 st) { return self->AMDGarnetPrimaryFramebuffer::setInterruptState(ir, st); }

OSObject *late_fb_alloc(const OSMetaClass *meta) {
#if GARNET_BOOTKC_LATEBIND
    if (!__atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE) ||
        !gState.fbParentC2 || !gState.fbParentVt || !meta ||
        gState.fbInstanceBytes < sizeof(AMDGarnetPrimaryFramebuffer)) {
        return nullptr;
    }
    void *mem = garnet_osobject_new(gState.fbInstanceBytes);
    if (!mem) return nullptr;
    bzero(mem, gState.fbInstanceBytes);
    new (mem) AMDGarnetPrimaryFramebuffer(meta);
    garnet_ioservice_d2(mem);
    bzero(mem, AMDGarnetPrimaryFramebuffer::kLateParentReserveBytes);
    gState.fbParentC2(mem, meta);
    if (*reinterpret_cast<const uintptr_t **>(mem) != (gState.fbParentVt + kVtableHeaderPtrs)) {
        RDNA4LOG("bootkc-latebind: IOFramebuffer::C2 wrote unexpected vptr");
        if (gState.fbParentD2) gState.fbParentD2(mem);
        garnet_osobject_delete(mem, gState.fbInstanceBytes);
        return nullptr;
    }
    *reinterpret_cast<uintptr_t **>(mem) = gState.fbLeafVt + kVtableHeaderPtrs;
    meta->instanceConstructed();
    return reinterpret_cast<OSObject *>(mem);
#else
    (void)meta;
    return nullptr;
#endif
}

void late_i2c_d1(void *self) {
    if (gState.i2cParentD2) gState.i2cParentD2(self);
}
void late_i2c_d0(void *self) {
    late_i2c_d1(self);
    garnet_osobject_delete(self, gState.i2cInstanceBytes);
}
const OSMetaClass *late_i2c_get_metaclass(const void *) { return gState.i2cLeafMeta; }
void late_i2c_stop(void *self, IOService *provider) {
    if (gState.i2cExtraOffset >= gState.i2cParentClassSize &&
        gState.i2cInstanceBytes >= gState.i2cExtraOffset + sizeof(LateI2CExtra)) {
        garnet_ddc_late_i2c_stop(late_i2c_extra(self)->headIndex);
    }
    if (gState.i2cParentVt) {
        const uintptr_t fn = gState.i2cParentVt[kVtableHeaderPtrs + gState.i2cSlots.stop];
        if (fn) reinterpret_cast<I2cStopFn>(fn)(self, provider);
    }
}
IOReturn late_i2c_start_io(void *self, IOI2CRequest *request) {
    if (gState.i2cExtraOffset < gState.i2cParentClassSize ||
        gState.i2cInstanceBytes < gState.i2cExtraOffset + sizeof(LateI2CExtra)) {
        return kIOReturnNotReady;
    }
    return garnet_ddc_late_i2c_start_io(late_i2c_extra(self)->headIndex, request);
}
OSObject *late_i2c_alloc(const OSMetaClass *meta) {
    if (!__atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE) ||
        !gState.i2cParentC2 || !gState.i2cParentVt || !meta ||
        gState.i2cInstanceBytes == 0u) {
        return nullptr;
    }
    void *mem = garnet_osobject_new(gState.i2cInstanceBytes);
    if (!mem) return nullptr;
    bzero(mem, gState.i2cInstanceBytes);
    gState.i2cParentC2(mem, meta);
    if (*reinterpret_cast<const uintptr_t **>(mem) != (gState.i2cParentVt + kVtableHeaderPtrs)) {
        RDNA4LOG("bootkc-latebind: IOI2CInterface::C2 wrote unexpected vptr");
        if (gState.i2cParentD2) gState.i2cParentD2(mem);
        garnet_osobject_delete(mem, gState.i2cInstanceBytes);
        return nullptr;
    }
    *reinterpret_cast<uintptr_t **>(mem) = gState.i2cLeafVt + kVtableHeaderPtrs;
    meta->instanceConstructed();
    return reinterpret_cast<OSObject *>(mem);
}

bool late_param_extra_valid() {
    return gState.paramExtraOffset >= gState.paramParentClassSize &&
           gState.paramInstanceBytes >= gState.paramExtraOffset + sizeof(LateParamHandlerExtra);
}

void late_param_d1(void *self) {
    if (gState.paramParentD2) gState.paramParentD2(self);
}
void late_param_d0(void *self) {
    late_param_d1(self);
    garnet_osobject_delete(self, gState.paramInstanceBytes);
}
const OSMetaClass *late_param_get_metaclass(const void *) { return gState.paramLeafMeta; }
void late_param_stop(void *self, IOService *provider) {
    if (late_param_extra_valid()) {
        garnet_ddc_late_param_stop(late_param_extra(self)->headIndex);
    }
    if (gState.paramParentVt) {
        const uintptr_t fn = gState.paramParentVt[kVtableHeaderPtrs + gState.paramSlots.stop];
        if (fn) reinterpret_cast<ParamStopFn>(fn)(self, provider);
    }
}
bool late_param_set_display(void *self, IOService *display) {
    if (!late_param_extra_valid()) return false;
    return garnet_ddc_late_param_set_display(late_param_extra(self)->headIndex, display);
}
bool late_param_do_integer_set(void *self, OSDictionary *params, const OSSymbol *paramName, uint32_t value) {
    if (!late_param_extra_valid()) return false;
    return garnet_ddc_late_param_do_integer_set(late_param_extra(self)->headIndex, params, paramName, value);
}
bool late_param_do_data_set(void *self, const OSSymbol *paramName, OSData *value) {
    if (!late_param_extra_valid()) return false;
    return garnet_ddc_late_param_do_data_set(late_param_extra(self)->headIndex, paramName, value);
}
bool late_param_do_update(void *self) {
    if (!late_param_extra_valid()) return false;
    return garnet_ddc_late_param_do_update(late_param_extra(self)->headIndex);
}
OSObject *late_param_alloc(const OSMetaClass *meta) {
    if (!__atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE) ||
        !gState.paramParentC2 || !gState.paramParentVt || !meta ||
        gState.paramInstanceBytes == 0u) {
        return nullptr;
    }
    void *mem = garnet_osobject_new(gState.paramInstanceBytes);
    if (!mem) return nullptr;
    bzero(mem, gState.paramInstanceBytes);
    gState.paramParentC2(mem, meta);
    if (*reinterpret_cast<const uintptr_t **>(mem) != (gState.paramParentVt + kVtableHeaderPtrs)) {
        RDNA4LOG("bootkc-latebind: IODisplayParameterHandler::C2 wrote unexpected vptr");
        if (gState.paramParentD2) gState.paramParentD2(mem);
        garnet_osobject_delete(mem, gState.paramInstanceBytes);
        return nullptr;
    }
    *reinterpret_cast<uintptr_t **>(mem) = gState.paramLeafVt + kVtableHeaderPtrs;
    meta->instanceConstructed();
    return reinterpret_cast<OSObject *>(mem);
}

void own_text_bounds(uintptr_t anchor, uintptr_t &lo, uintptr_t &hi) {
    const uintptr_t kaddr = static_cast<uintptr_t>(kmod_info.address);
    const uintptr_t ksize = static_cast<uintptr_t>(kmod_info.size);
    if (kaddr != 0u && ksize != 0u && anchor >= kaddr && (anchor - kaddr) < ksize) {
        lo = kaddr;
        hi = kaddr + ksize;
        return;
    }
    lo = anchor - 0x400000u;
    hi = anchor + 0x400000u;
}

void demand_load_syskc_families(bool needGfx, bool needAcc) {
    if (needGfx) (void)OSKextLoadKextWithIdentifier(kIOGraphicsBundleID);
    if (needAcc) (void)OSKextLoadKextWithIdentifier(kIOAccel2BundleID);
}

struct SysKcResolveScratch {
    struct vnode_attr                   va;
    FilesetEntrySlice                   gfxSlice;
    FilesetEntrySlice                   accSlice;
    SubimageMeta                        gfxMeta;
    SubimageMeta                        accDiskMeta;
    SubimageMeta                        liveMeta;
    SubimageMeta                        liveAccHdrMeta;
    SymbolQuery                         coreQueries[5];
    OptionalDdcSymbols                  ddcSyms;
    PrimaryFbResolvedLayout             fbLayout;
    IOI2CResolvedLayout                 i2cLayout;
    IODisplayParamHandlerResolvedLayout paramLayout;
    VtableSlotCheck                     fbPureChecks[kIOFramebufferPureCount];
    VtableSlotCheck                     i2cPureChecks[1];
    VtableSlotCheck                     paramPureChecks[kIODisplayParamHandlerPureCount];
    SlotPatch                           fbPatches[kPrimaryFbOverrideCount];
    SlotPatch                           i2cPatches[5];
    SlotPatch                           paramPatches[kIODisplayParamHandlerOverrideCount];
};

LateBindStatus resolve_and_verify_syskc(bool registerClasses, bool requestDemandLoad) {
    const OSMetaClass *liveFbMeta    = lookup_metaclass("IOFramebuffer");
    const OSMetaClass *liveAccMeta   = lookup_metaclass("IOGraphicsAccelerator2");
    if (requestDemandLoad && (!liveFbMeta || !liveAccMeta)) {
        demand_load_syskc_families(!liveFbMeta, !liveAccMeta);
        if (!liveFbMeta)  liveFbMeta  = lookup_metaclass("IOFramebuffer");
        if (!liveAccMeta) liveAccMeta = lookup_metaclass("IOGraphicsAccelerator2");
    }
    if (!liveFbMeta || !liveAccMeta) return LateBindStatus::kMissingSymbol;

    // Optional DDC metaclasses (miss disables DDC tier only, never PrimaryFB).
    const OSMetaClass *liveI2cMeta   = lookup_metaclass("IOI2CInterface");
    const OSMetaClass *liveParamMeta = lookup_metaclass("IODisplayParameterHandler");

    const uint32_t liveFbClassSize = liveFbMeta->getClassSize();
#if GARNET_BOOTKC_LATEBIND
    if (liveFbClassSize > AMDGarnetPrimaryFramebuffer::kLateParentReserveBytes) {
        return LateBindStatus::kClassSizeMismatch;
    }
    const uint32_t fbInstBytes = static_cast<uint32_t>(sizeof(AMDGarnetPrimaryFramebuffer));
    const LateBindStatus fbLaySt = validate_late_instance_layout(
        liveFbClassSize, AMDGarnetPrimaryFramebuffer::kLateParentReserveBytes, fbInstBytes);
#else
    const uint32_t fbExtraOff = (liveFbClassSize + 15u) & ~15u;
    const uint32_t fbInstBytes = static_cast<uint32_t>(sizeof(AMDGarnetPrimaryFramebuffer)) > fbExtraOff
        ? static_cast<uint32_t>(sizeof(AMDGarnetPrimaryFramebuffer))
        : (fbExtraOff + 16u);
    const LateBindStatus fbLaySt = validate_late_instance_layout(liveFbClassSize, fbExtraOff, fbInstBytes);
#endif
    if (fbLaySt != LateBindStatus::kOk) return fbLaySt;

    uint32_t liveI2cClassSize = 0u, i2cExtraOff = 0u, i2cInstBytes = 0u;
    uint32_t liveParamClassSize = 0u, paramExtraOff = 0u, paramInstBytes = 0u;
    bool ddcCandidate = (liveI2cMeta != nullptr && liveParamMeta != nullptr);
    if (ddcCandidate) {
        liveI2cClassSize = liveI2cMeta->getClassSize();
        i2cExtraOff = (liveI2cClassSize + 15u) & ~15u;
        i2cInstBytes = i2cExtraOff + static_cast<uint32_t>(sizeof(LateI2CExtra));
        liveParamClassSize = liveParamMeta->getClassSize();
        paramExtraOff = (liveParamClassSize + 15u) & ~15u;
        paramInstBytes = paramExtraOff + static_cast<uint32_t>(sizeof(LateParamHandlerExtra));
        if (validate_late_instance_layout(liveI2cClassSize, i2cExtraOff, i2cInstBytes) != LateBindStatus::kOk ||
            validate_late_instance_layout(liveParamClassSize, paramExtraOff, paramInstBytes) != LateBindStatus::kOk) {
            ddcCandidate = false;
        }
    }

    SysKcResolveScratch *sc = static_cast<SysKcResolveScratch *>(IOMalloc(sizeof(SysKcResolveScratch)));
    if (!sc) return LateBindStatus::kReadFailed;
    bzero(sc, sizeof(*sc));
    struct ScratchGuard {
        SysKcResolveScratch *p;
        ~ScratchGuard() { if (p) IOFree(p, sizeof(SysKcResolveScratch)); }
    } scGuard { sc };

    vfs_context_t ctx = vfs_context_current();
    if (!ctx) return LateBindStatus::kOpenFailed;

    vnode_t vp = nullptr;
    if (vnode_open(kSysKCPath, FREAD | O_NOFOLLOW, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx) != 0 || !vp) {
        return LateBindStatus::kOpenFailed;
    }

    VATTR_INIT(&sc->va);
    VATTR_WANTED(&sc->va, va_data_size);
    if (vnode_getattr(vp, &sc->va, ctx) != 0 || !VATTR_IS_SUPPORTED(&sc->va, va_data_size)) {
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }
    const uint64_t fileSize = static_cast<uint64_t>(sc->va.va_data_size);
    if (fileSize < 64ULL || fileSize > kMaxSysKCFileBytes) {
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kInvalidHeader;
    }

    const size_t topReadLen = (fileSize < kHdrReadCap) ? static_cast<size_t>(fileSize) : kHdrReadCap;
    uint8_t *topBuf = static_cast<uint8_t *>(IOMalloc(topReadLen));
    if (!topBuf) {
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }
    if (!read_exact_vnode(vp, ctx, 0, topBuf, topReadLen)) {
        IOFree(topBuf, topReadLen);
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }

    LateBindStatus st = parse_fileset_entry(topBuf, topReadLen, fileSize, kIOGraphicsBundleID, sc->gfxSlice);
    const bool haveAccSlice =
        (parse_fileset_entry(topBuf, topReadLen, fileSize, kIOAccel2BundleID, sc->accSlice) == LateBindStatus::kOk);
    IOFree(topBuf, topReadLen);
    if (st != LateBindStatus::kOk) {
        vnode_close(vp, FREAD, ctx);
        return st;
    }
    if (!haveAccSlice) {
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kMissingFileset;
    }

    uint8_t *subBuf = static_cast<uint8_t *>(IOMalloc(kSubHdrReadLen));
    if (!subBuf) {
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }
    const size_t gfxHdrLen = (fileSize - sc->gfxSlice.fileoff < kSubHdrReadLen)
        ? static_cast<size_t>(fileSize - sc->gfxSlice.fileoff) : kSubHdrReadLen;
    if (!read_exact_vnode(vp, ctx, static_cast<off_t>(sc->gfxSlice.fileoff), subBuf, gfxHdrLen)) {
        IOFree(subBuf, kSubHdrReadLen);
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }
    st = parse_subimage_meta(subBuf, gfxHdrLen, fileSize, true, sc->gfxMeta);
    if (st != LateBindStatus::kOk) {
        IOFree(subBuf, kSubHdrReadLen);
        vnode_close(vp, FREAD, ctx);
        return st;
    }

    const size_t accHdrLen = (fileSize - sc->accSlice.fileoff < kSubHdrReadLen)
        ? static_cast<size_t>(fileSize - sc->accSlice.fileoff) : kSubHdrReadLen;
    if (!read_exact_vnode(vp, ctx, static_cast<off_t>(sc->accSlice.fileoff), subBuf, accHdrLen)) {
        IOFree(subBuf, kSubHdrReadLen);
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }
    st = parse_subimage_meta(subBuf, accHdrLen, fileSize, true, sc->accDiskMeta);
    IOFree(subBuf, kSubHdrReadLen);
    if (st != LateBindStatus::kOk) {
        vnode_close(vp, FREAD, ctx);
        return st;
    }

    uint64_t diskAccMetaAddr = 0ULL;
    {
        const size_t accNlistBytes = static_cast<size_t>(sc->accDiskMeta.nsyms) * 16u;
        const size_t accStrBytes   = static_cast<size_t>(sc->accDiskMeta.strsize);
        uint8_t *accNlist = static_cast<uint8_t *>(IOMalloc(accNlistBytes));
        uint8_t *accStr   = static_cast<uint8_t *>(IOMalloc(accStrBytes));
        if (!accNlist || !accStr) {
            if (accNlist) IOFree(accNlist, accNlistBytes);
            if (accStr)   IOFree(accStr, accStrBytes);
            vnode_close(vp, FREAD, ctx);
            return LateBindStatus::kReadFailed;
        }
        const bool accReadOk =
            read_exact_vnode(vp, ctx, static_cast<off_t>(sc->accDiskMeta.symoff), accNlist, accNlistBytes) &&
            read_exact_vnode(vp, ctx, static_cast<off_t>(sc->accDiskMeta.stroff), accStr, accStrBytes);
        SymbolQuery accQ[1] = { { kSymIOGraphicsAccel2Meta, 0ULL, false } };
        const LateBindStatus accSymSt = accReadOk
            ? resolve_symtab_queries(accNlist, sc->accDiskMeta.nsyms, accStr, sc->accDiskMeta.strsize, accQ, 1u)
            : LateBindStatus::kReadFailed;
        IOFree(accNlist, accNlistBytes);
        IOFree(accStr, accStrBytes);
        if (accSymSt != LateBindStatus::kOk) {
            vnode_close(vp, FREAD, ctx);
            return accSymSt;
        }
        diskAccMetaAddr = accQ[0].diskAddr;
    }

    const size_t nlistBytes = static_cast<size_t>(sc->gfxMeta.nsyms) * 16u;
    const size_t strBytes   = static_cast<size_t>(sc->gfxMeta.strsize);
    uint8_t *nlistBuf = static_cast<uint8_t *>(IOMalloc(nlistBytes));
    uint8_t *strBuf   = static_cast<uint8_t *>(IOMalloc(strBytes));
    if (!nlistBuf || !strBuf) {
        if (nlistBuf) IOFree(nlistBuf, nlistBytes);
        if (strBuf)   IOFree(strBuf, strBytes);
        vnode_close(vp, FREAD, ctx);
        return LateBindStatus::kReadFailed;
    }
    const bool readSymOk =
        read_exact_vnode(vp, ctx, static_cast<off_t>(sc->gfxMeta.symoff), nlistBuf, nlistBytes) &&
        read_exact_vnode(vp, ctx, static_cast<off_t>(sc->gfxMeta.stroff), strBuf, strBytes);
    vnode_close(vp, FREAD, ctx);
    auto freeGfxSymtab = [&]() {
        if (nlistBuf) { IOFree(nlistBuf, nlistBytes); nlistBuf = nullptr; }
        if (strBuf)   { IOFree(strBuf, strBytes);     strBuf = nullptr; }
    };
    if (!readSymOk) {
        freeGfxSymtab();
        return LateBindStatus::kReadFailed;
    }

    sc->coreQueries[0] = { kSymIOFramebufferMeta,        0ULL, false };
    sc->coreQueries[1] = { kSymIOFramebufferVtable,      0ULL, false };
    sc->coreQueries[2] = { kSymIOFramebufferC2,          0ULL, false };
    sc->coreQueries[3] = { kSymIOFramebufferD2,          0ULL, false };
    sc->coreQueries[4] = { kSymIOFramebufferHandleEvent, 0ULL, false };
    st = resolve_symtab_queries(nlistBuf, sc->gfxMeta.nsyms, strBuf, sc->gfxMeta.strsize,
                                sc->coreQueries, 5u);
    if (st != LateBindStatus::kOk) {
        freeGfxSymtab();
        return st;
    }

    if (ddcCandidate) {
        ddcCandidate = resolve_optional_ddc_symbols(
            nlistBuf, sc->gfxMeta.nsyms, strBuf, sc->gfxMeta.strsize, sc->ddcSyms);
        if (!ddcCandidate) {
            RDNA4LOG("bootkc-latebind: optional DDC symbol tier incomplete; disabling late-bound DDC only");
        }
    }

    uint64_t slide = 0ULL;
    const uint64_t liveFbAddr  = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(liveFbMeta));
    const uint64_t liveAccAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(liveAccMeta));
    st = verify_dual_anchor_slide(liveFbAddr, sc->coreQueries[0].diskAddr,
                                  liveAccAddr, diskAccMetaAddr, slide);
    if (st != LateBindStatus::kOk) {
        freeGfxSymtab();
        return st;
    }

    const uint64_t liveGfxHdrAddr = sc->gfxSlice.vmaddr + slide;
    const uint64_t liveAccHdrAddr = sc->accSlice.vmaddr + slide;
    if (!is_canonical_kernel_addr(liveGfxHdrAddr) || !is_canonical_kernel_addr(liveAccHdrAddr)) {
        freeGfxSymtab();
        return LateBindStatus::kNonCanonicalAddress;
    }
    const uint8_t *liveGfxHdr = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(liveGfxHdrAddr));
    st = parse_subimage_meta(liveGfxHdr, 4096u, 0ULL, false, sc->liveMeta);
    if (st != LateBindStatus::kOk) { freeGfxSymtab(); return st; }
    st = verify_live_uuid(sc->gfxMeta.uuid, sc->liveMeta.uuid);
    if (st != LateBindStatus::kOk) { freeGfxSymtab(); return st; }

    const uint8_t *liveAccHdr = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(liveAccHdrAddr));
    st = parse_subimage_meta(liveAccHdr, 4096u, 0ULL, false, sc->liveAccHdrMeta);
    if (st != LateBindStatus::kOk) { freeGfxSymtab(); return st; }
    st = verify_live_uuid(sc->accDiskMeta.uuid, sc->liveAccHdrMeta.uuid);
    if (st != LateBindStatus::kOk) { freeGfxSymtab(); return st; }

    const uint64_t textLo = sc->gfxMeta.textVmAddr + slide;
    const uint64_t textHi = textLo + sc->gfxMeta.textVmSize;
    if (!is_canonical_kernel_addr(textLo) || textHi <= textLo) {
        freeGfxSymtab();
        return LateBindStatus::kNonCanonicalAddress;
    }
    const uint64_t liveFbC2 = sc->coreQueries[2].diskAddr + slide;
    const uint64_t liveFbD2 = sc->coreQueries[3].diskAddr + slide;
    const uint64_t liveFbHe = sc->coreQueries[4].diskAddr + slide;
    const uint64_t coreNonVirtAddrs[3] = { liveFbC2, liveFbD2, liveFbHe };
    for (uint32_t i = 0u; i < 3u; ++i) {
        const uint64_t fnAddr = coreNonVirtAddrs[i];
        uint8_t prologue[8] {};
        if (fnAddr >= textLo && fnAddr + 8ULL <= textHi) {
            memcpy(prologue, reinterpret_cast<const void *>(static_cast<uintptr_t>(fnAddr)), 8u);
        }
        st = verify_x86_64_prologue(prologue, fnAddr, textLo, textHi);
        if (st != LateBindStatus::kOk) {
            freeGfxSymtab();
            return st;
        }
    }

    const uint64_t liveFbVtAddr = sc->coreQueries[1].diskAddr + slide;
    if (!is_canonical_kernel_addr(liveFbVtAddr)) {
        freeGfxSymtab();
        return LateBindStatus::kNonCanonicalAddress;
    }
    const uintptr_t *liveFbVt =
        reinterpret_cast<const uintptr_t *>(static_cast<uintptr_t>(liveFbVtAddr));
    uint32_t probeSlots = 0u;
    if ((st = measure_vtable_slots(liveFbVt, kIOFramebufferMinSlots, kMaxVtableSlots, probeSlots)) !=
        LateBindStatus::kOk) {
        freeGfxSymtab();
        return st;
    }
    uintptr_t pureVirtAddr = 0u;
    uint32_t uniquePureCandidates = 0u;
    for (uint32_t i = 0u; i < probeSlots; ++i) {
        const uintptr_t cand = liveFbVt[2u + i];
        if (cand == 0u || (cand >= textLo && cand < textHi)) continue;
        bool seenEarlier = false;
        for (uint32_t j = 0u; j < i; ++j) {
            if (liveFbVt[2u + j] == cand) { seenEarlier = true; break; }
        }
        if (seenEarlier) continue;
        uint32_t hits = 0u;
        for (uint32_t j = i; j < probeSlots; ++j) {
            if (liveFbVt[2u + j] == cand) ++hits;
        }
        if (hits == kIOFramebufferPureCount) {
            pureVirtAddr = cand;
            ++uniquePureCandidates;
        }
    }
    if (uniquePureCandidates != 1u || pureVirtAddr == 0u) {
        freeGfxSymtab();
        return LateBindStatus::kVtablePureMismatch;
    }

    st = resolve_ioframebuffer_layout(nlistBuf, sc->gfxMeta.nsyms, strBuf, sc->gfxMeta.strsize,
                                      slide, liveFbVt, liveFbClassSize, pureVirtAddr, sc->fbLayout,
                                      ::_ZTV9IOService);
    freeGfxSymtab();
    if (st != LateBindStatus::kOk) return st;

    for (uint32_t i = 0u; i < kIOFramebufferPureCount; ++i) {
        sc->fbPureChecks[i] = { sc->fbLayout.pureSlots[i], 0ULL, true };
    }
    const ParentClassSpec fbSpec = {
        "AMDGarnetPrimaryFramebuffer", "IOFramebuffer",
        sc->fbLayout.classSize, sc->fbLayout.nslots,
    };
    const VtableGateDetail fbDet = verify_parent_vtable(
        liveFbVt, liveFbClassSize, fbSpec, sc->fbPureChecks, kIOFramebufferPureCount, pureVirtAddr);
    if (fbDet.status != LateBindStatus::kOk) return fbDet.status;

    uintptr_t ownLo = 0u, ownHi = 0u;
    own_text_bounds(reinterpret_cast<uintptr_t>(&late_fb_d1), ownLo, ownHi);
    const PrimaryFbSlotMap &s = sc->fbLayout.slots;
    sc->fbPatches[0]  = { s.d1,                  reinterpret_cast<uintptr_t>(&late_fb_d1) };
    sc->fbPatches[1]  = { s.d0,                  reinterpret_cast<uintptr_t>(&late_fb_d0) };
    sc->fbPatches[2]  = { s.getMetaClass,        reinterpret_cast<uintptr_t>(&late_fb_get_metaclass) };
    sc->fbPatches[3]  = { s.free,                reinterpret_cast<uintptr_t>(&late_fb_free) };
    sc->fbPatches[4]  = { s.setProperties,       reinterpret_cast<uintptr_t>(&late_fb_set_properties) };
    sc->fbPatches[5]  = { s.probe,               reinterpret_cast<uintptr_t>(&late_fb_probe) };
    sc->fbPatches[6]  = { s.start,               reinterpret_cast<uintptr_t>(&late_fb_start) };
    sc->fbPatches[7]  = { s.stop,                reinterpret_cast<uintptr_t>(&late_fb_stop) };
    sc->fbPatches[8]  = { s.message,             reinterpret_cast<uintptr_t>(&late_fb_message) };
    sc->fbPatches[9]  = { s.doI2CRequest,        reinterpret_cast<uintptr_t>(&late_fb_do_i2c_request) };
    sc->fbPatches[10] = { s.setGammaTable5,      reinterpret_cast<uintptr_t>(&late_fb_set_gamma5) };
    sc->fbPatches[11] = { s.isConsoleDevice,     reinterpret_cast<uintptr_t>(&late_fb_is_console) };
    sc->fbPatches[12] = { s.getApertureRange,    reinterpret_cast<uintptr_t>(&late_fb_get_aperture_range) };
    sc->fbPatches[13] = { s.getVRAMRange,        reinterpret_cast<uintptr_t>(&late_fb_get_vram_range) };
    sc->fbPatches[14] = { s.enableController,    reinterpret_cast<uintptr_t>(&late_fb_enable_controller) };
    sc->fbPatches[15] = { s.getPixelFormats,     reinterpret_cast<uintptr_t>(&late_fb_get_pixel_formats) };
    sc->fbPatches[16] = { s.getDisplayModeCount, reinterpret_cast<uintptr_t>(&late_fb_get_mode_count) };
    sc->fbPatches[17] = { s.getDisplayModes,     reinterpret_cast<uintptr_t>(&late_fb_get_modes) };
    sc->fbPatches[18] = { s.getInfoForMode,      reinterpret_cast<uintptr_t>(&late_fb_get_mode_info) };
    sc->fbPatches[19] = { s.getPixelFmtsForMode, reinterpret_cast<uintptr_t>(&late_fb_get_pixel_fmts_for_mode) };
    sc->fbPatches[20] = { s.getPixelInfo,        reinterpret_cast<uintptr_t>(&late_fb_get_pixel_info) };
    sc->fbPatches[21] = { s.getCurrentMode,      reinterpret_cast<uintptr_t>(&late_fb_get_current_mode) };
    sc->fbPatches[22] = { s.setDisplayMode,      reinterpret_cast<uintptr_t>(&late_fb_set_display_mode) };
    sc->fbPatches[23] = { s.getStartupMode,      reinterpret_cast<uintptr_t>(&late_fb_get_startup_mode) };
    sc->fbPatches[24] = { s.setCLUTWithEntries,  reinterpret_cast<uintptr_t>(&late_fb_set_clut) };
    sc->fbPatches[25] = { s.setGammaTable4,      reinterpret_cast<uintptr_t>(&late_fb_set_gamma4) };
    sc->fbPatches[26] = { s.setAttribute,        reinterpret_cast<uintptr_t>(&late_fb_set_attr) };
    sc->fbPatches[27] = { s.getAttribute,        reinterpret_cast<uintptr_t>(&late_fb_get_attr) };
    sc->fbPatches[28] = { s.getTimingInfo,       reinterpret_cast<uintptr_t>(&late_fb_get_timing_info) };
    sc->fbPatches[29] = { s.validateTiming,      reinterpret_cast<uintptr_t>(&late_fb_validate_timing) };
    sc->fbPatches[30] = { s.setDetailedTimings,  reinterpret_cast<uintptr_t>(&late_fb_set_detailed_timings) };
    sc->fbPatches[31] = { s.getConnectionCount,  reinterpret_cast<uintptr_t>(&late_fb_get_conn_count) };
    sc->fbPatches[32] = { s.setAttrForConn,      reinterpret_cast<uintptr_t>(&late_fb_set_attr_conn) };
    sc->fbPatches[33] = { s.getAttrForConn,      reinterpret_cast<uintptr_t>(&late_fb_get_attr_conn) };
    sc->fbPatches[34] = { s.setCursorImage,      reinterpret_cast<uintptr_t>(&late_fb_set_cursor_image) };
    sc->fbPatches[35] = { s.setCursorState,      reinterpret_cast<uintptr_t>(&late_fb_set_cursor_state) };
    sc->fbPatches[36] = { s.hasDDCConnect,       reinterpret_cast<uintptr_t>(&late_fb_has_ddc_connect) };
    sc->fbPatches[37] = { s.getDDCBlock,         reinterpret_cast<uintptr_t>(&late_fb_get_ddc_block) };
    sc->fbPatches[38] = { s.registerInterrupt,   reinterpret_cast<uintptr_t>(&late_fb_register_irq) };
    sc->fbPatches[39] = { s.unregisterInterrupt, reinterpret_cast<uintptr_t>(&late_fb_unregister_irq) };
    sc->fbPatches[40] = { s.setInterruptState,   reinterpret_cast<uintptr_t>(&late_fb_set_irq_state) };

    st = synthesize_vtable(gState.fbLeafVt, kVtStoragePtrs, liveFbVt, sc->fbLayout.nslots,
                           sc->fbPatches, kPrimaryFbOverrideCount, ownLo, ownHi, nullptr, pureVirtAddr);
    if (st != LateBindStatus::kOk) return st;

    // Optional DDC feature tier: verify IOI2CInterface + IODisplayParameterHandler +
    // IODisplay keys independently; any mismatch disables DDC only, keeping PrimaryFB alive.
    bool ddcReady = false;
    uint64_t liveI2cC2 = 0ULL, liveI2cD2 = 0ULL, liveI2cReg = 0ULL;
    uint64_t liveParamC2 = 0ULL, liveParamD2 = 0ULL, liveDispAddP = 0ULL, liveDispSetP = 0ULL;
    uint64_t liveKeyAddrs[kDisplayKeyCount] {};
    const uintptr_t *liveI2cVt = nullptr;
    const uintptr_t *liveParamVt = nullptr;
    if (ddcCandidate && liveI2cMeta && liveParamMeta && sc->ddcSyms.complete) {
        const uint64_t liveI2cAddr   = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(liveI2cMeta));
        const uint64_t liveParamAddr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(liveParamMeta));
        bool ok = (liveI2cAddr == sc->ddcSyms.i2cMeta + slide) &&
                  (liveParamAddr == sc->ddcSyms.paramMeta + slide);
        if (ok) {
            liveI2cC2    = sc->ddcSyms.i2cC2 + slide;
            liveI2cD2    = sc->ddcSyms.i2cD2 + slide;
            liveI2cReg   = sc->ddcSyms.i2cRegisterI2C + slide;
            liveParamC2  = sc->ddcSyms.paramC2 + slide;
            liveParamD2  = sc->ddcSyms.paramD2 + slide;
            liveDispAddP = sc->ddcSyms.dispAddParam + slide;
            liveDispSetP = sc->ddcSyms.dispSetParam + slide;
            const uint64_t ddcFns[7] = {
                liveI2cC2, liveI2cD2, liveI2cReg,
                liveParamC2, liveParamD2, liveDispAddP, liveDispSetP
            };
            for (uint32_t i = 0u; ok && i < 7u; ++i) {
                ok = (verify_x86_64_prologue(
                          reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(ddcFns[i])),
                          ddcFns[i], textLo, textHi) == LateBindStatus::kOk);
            }
        }
        for (uint32_t i = 0u; ok && i < kDisplayKeyCount; ++i) {
            const uint64_t keyAddr = sc->ddcSyms.displayKeys[i] + slide;
            if (!is_canonical_kernel_addr(keyAddr) || (keyAddr & 7ULL) != 0ULL) {
                ok = false;
            } else {
                liveKeyAddrs[i] = keyAddr;
            }
        }
        if (ok) {
            const uint64_t liveI2cVtAddr   = sc->ddcSyms.i2cVtable + slide;
            const uint64_t liveParamVtAddr = sc->ddcSyms.paramVtable + slide;
            ok = is_canonical_kernel_addr(liveI2cVtAddr) && is_canonical_kernel_addr(liveParamVtAddr);
            if (ok) {
                liveI2cVt   = reinterpret_cast<const uintptr_t *>(static_cast<uintptr_t>(liveI2cVtAddr));
                liveParamVt = reinterpret_cast<const uintptr_t *>(static_cast<uintptr_t>(liveParamVtAddr));
                ok = (resolve_ioi2cinterface_layout(liveI2cVt, liveI2cClassSize, pureVirtAddr,
                                                    sc->fbLayout.slots.stop, sc->i2cLayout) == LateBindStatus::kOk) &&
                     (resolve_iodisplay_param_handler_layout(liveParamVt, liveParamClassSize, pureVirtAddr,
                                                             sc->fbLayout.slots.stop, sc->paramLayout) == LateBindStatus::kOk);
            }
        }
        if (ok) {
            sc->i2cPureChecks[0] = { sc->i2cLayout.startIO, 0ULL, true };
            const ParentClassSpec i2cSpec = {
                "GarnetI2CInterface", "IOI2CInterface",
                sc->i2cLayout.classSize, sc->i2cLayout.nslots,
            };
            const VtableGateDetail i2cDet = verify_parent_vtable(
                liveI2cVt, liveI2cClassSize, i2cSpec, sc->i2cPureChecks, 1u, pureVirtAddr);
            sc->paramPureChecks[0] = { sc->paramLayout.setDisplay,   0ULL, true };
            sc->paramPureChecks[1] = { sc->paramLayout.doIntegerSet, 0ULL, true };
            sc->paramPureChecks[2] = { sc->paramLayout.doDataSet,    0ULL, true };
            sc->paramPureChecks[3] = { sc->paramLayout.doUpdate,     0ULL, true };
            const ParentClassSpec paramSpec = {
                "GarnetDisplayParameterHandler", "IODisplayParameterHandler",
                sc->paramLayout.classSize, sc->paramLayout.nslots,
            };
            const VtableGateDetail paramDet = verify_parent_vtable(
                liveParamVt, liveParamClassSize, paramSpec,
                sc->paramPureChecks, kIODisplayParamHandlerPureCount, pureVirtAddr);
            ok = (i2cDet.status == LateBindStatus::kOk) && (paramDet.status == LateBindStatus::kOk);
        }
        if (ok) {
            sc->i2cPatches[0] = { sc->i2cLayout.d1,           reinterpret_cast<uintptr_t>(&late_i2c_d1) };
            sc->i2cPatches[1] = { sc->i2cLayout.d0,           reinterpret_cast<uintptr_t>(&late_i2c_d0) };
            sc->i2cPatches[2] = { sc->i2cLayout.getMetaClass, reinterpret_cast<uintptr_t>(&late_i2c_get_metaclass) };
            sc->i2cPatches[3] = { sc->i2cLayout.stop,         reinterpret_cast<uintptr_t>(&late_i2c_stop) };
            sc->i2cPatches[4] = { sc->i2cLayout.startIO,      reinterpret_cast<uintptr_t>(&late_i2c_start_io) };
            sc->paramPatches[0] = { sc->paramLayout.d1,           reinterpret_cast<uintptr_t>(&late_param_d1) };
            sc->paramPatches[1] = { sc->paramLayout.d0,           reinterpret_cast<uintptr_t>(&late_param_d0) };
            sc->paramPatches[2] = { sc->paramLayout.getMetaClass, reinterpret_cast<uintptr_t>(&late_param_get_metaclass) };
            sc->paramPatches[3] = { sc->paramLayout.stop,         reinterpret_cast<uintptr_t>(&late_param_stop) };
            sc->paramPatches[4] = { sc->paramLayout.setDisplay,   reinterpret_cast<uintptr_t>(&late_param_set_display) };
            sc->paramPatches[5] = { sc->paramLayout.doIntegerSet, reinterpret_cast<uintptr_t>(&late_param_do_integer_set) };
            sc->paramPatches[6] = { sc->paramLayout.doDataSet,    reinterpret_cast<uintptr_t>(&late_param_do_data_set) };
            sc->paramPatches[7] = { sc->paramLayout.doUpdate,     reinterpret_cast<uintptr_t>(&late_param_do_update) };
            ok = (synthesize_vtable(gState.i2cLeafVt, kVtStoragePtrs, liveI2cVt, sc->i2cLayout.nslots,
                                    sc->i2cPatches, 5u, ownLo, ownHi, nullptr, pureVirtAddr) == LateBindStatus::kOk) &&
                 (synthesize_vtable(gState.paramLeafVt, kVtStoragePtrs, liveParamVt, sc->paramLayout.nslots,
                                    sc->paramPatches, kIODisplayParamHandlerOverrideCount,
                                    ownLo, ownHi, nullptr, pureVirtAddr) == LateBindStatus::kOk);
        }
        ddcReady = ok;
        if (!ddcReady) {
            RDNA4LOG("bootkc-latebind: optional DDC tier verification failed; continuing with PrimaryFB only");
        }
    }

    gState.slide                  = slide;
    gState.fbParentClassSize      = sc->fbLayout.classSize;
    gState.fbInstanceBytes        = fbInstBytes;
    gState.fbNSlots               = sc->fbLayout.nslots;
    gState.fbConvertCursorSlot    = sc->fbLayout.convertCursorSlot;
    gState.hasFbConvertCursorSlot = sc->fbLayout.hasConvertCursorSlot;
    gState.fbSlots                = sc->fbLayout.slots;
    gState.fbParentMeta           = liveFbMeta;
    gState.fbParentVt             = liveFbVt;
    gState.fbParentC2             = reinterpret_cast<ParentC2Fn>(static_cast<uintptr_t>(liveFbC2));
    gState.fbParentD2             = reinterpret_cast<ParentD2Fn>(static_cast<uintptr_t>(liveFbD2));
    gState.fbHandleEvent          = reinterpret_cast<HandleEventFn>(static_cast<uintptr_t>(liveFbHe));
    if (!gState.hasFbConvertCursorSlot) {
        RDNA4LOG("bootkc-latebind: IOFramebuffer::convertCursorImage symbol not resolved; HW cursor convert disabled");
    }

    if (ddcReady) {
        gState.i2cParentClassSize   = sc->i2cLayout.classSize;
        gState.i2cExtraOffset       = i2cExtraOff;
        gState.i2cInstanceBytes     = i2cInstBytes;
        gState.i2cSlots             = sc->i2cLayout;
        gState.i2cParentMeta        = liveI2cMeta;
        gState.i2cParentVt          = liveI2cVt;
        gState.i2cParentC2          = reinterpret_cast<ParentC2Fn>(static_cast<uintptr_t>(liveI2cC2));
        gState.i2cParentD2          = reinterpret_cast<ParentD2Fn>(static_cast<uintptr_t>(liveI2cD2));
        gState.i2cRegisterFn        = reinterpret_cast<I2cRegisterFn>(static_cast<uintptr_t>(liveI2cReg));

        gState.paramParentClassSize = sc->paramLayout.classSize;
        gState.paramExtraOffset     = paramExtraOff;
        gState.paramInstanceBytes   = paramInstBytes;
        gState.paramSlots           = sc->paramLayout;
        gState.paramParentMeta      = liveParamMeta;
        gState.paramParentVt        = liveParamVt;
        gState.paramParentC2        = reinterpret_cast<ParentC2Fn>(static_cast<uintptr_t>(liveParamC2));
        gState.paramParentD2        = reinterpret_cast<ParentD2Fn>(static_cast<uintptr_t>(liveParamD2));
        gState.dispAddParamFn       = reinterpret_cast<DisplayAddParamFn>(static_cast<uintptr_t>(liveDispAddP));
        gState.dispSetParamFn       = reinterpret_cast<DisplaySetParamFn>(static_cast<uintptr_t>(liveDispSetP));
        for (uint32_t i = 0u; i < kDisplayKeyCount; ++i) {
            gState.displayKeyPtrs[i] =
                reinterpret_cast<const OSSymbol * const *>(static_cast<uintptr_t>(liveKeyAddrs[i]));
        }
        gState.ddcSupported = true;
    } else {
        gState.i2cParentMeta  = nullptr;
        gState.i2cParentVt    = nullptr;
        gState.i2cParentC2    = nullptr;
        gState.i2cParentD2    = nullptr;
        gState.i2cRegisterFn  = nullptr;
        gState.paramParentMeta = nullptr;
        gState.paramParentVt   = nullptr;
        gState.paramParentC2   = nullptr;
        gState.paramParentD2   = nullptr;
        gState.dispAddParamFn  = nullptr;
        gState.dispSetParamFn  = nullptr;
        for (uint32_t i = 0u; i < kDisplayKeyCount; ++i) gState.displayKeyPtrs[i] = nullptr;
        gState.ddcSupported = false;
    }

    if (registerClasses && !gState.fbLeafMeta) {
        const garnet_kext_lock::Guard kextLock;
        if (!kextLock.held()) RDNA4LOG("bootkc-latebind: kext lock not found; registering classes without it");
        void *modHandle = OSMetaClass::preModLoad("org.garnet.driver");
        if (!modHandle) return LateBindStatus::kMetaClassRegFailed;
        gState.fbLeafMeta = new (gState.fbMetaStorage) LateMetaClass(
            "AMDGarnetPrimaryFramebuffer", liveFbMeta,
            static_cast<unsigned int>(gState.fbInstanceBytes), &late_fb_alloc);
        if (ddcReady) {
            gState.i2cLeafMeta = new (gState.i2cMetaStorage) LateMetaClass(
                "GarnetI2CInterface", liveI2cMeta,
                static_cast<unsigned int>(gState.i2cInstanceBytes), &late_i2c_alloc);
            gState.paramLeafMeta = new (gState.paramMetaStorage) LateMetaClass(
                "GarnetDisplayParameterHandler", liveParamMeta,
                static_cast<unsigned int>(gState.paramInstanceBytes), &late_param_alloc);
        }
        const IOReturn kr = OSMetaClass::postModLoad(modHandle);
        if (kr != kIOReturnSuccess) {
            gState.fbLeafMeta    = nullptr;
            gState.i2cLeafMeta   = nullptr;
            gState.paramLeafMeta = nullptr;
            return LateBindStatus::kMetaClassRegFailed;
        }
    }

    __atomic_store_n(&gState.armed, true, __ATOMIC_RELEASE);
    return LateBindStatus::kOk;
}

bool set_dict_str(OSDictionary *dict, const char *key, const char *val) {
    OSString *s = OSString::withCString(val);
    if (!s) return false;
    const bool ok = dict->setObject(key, s);
    s->release();
    return ok;
}

uint64_t pci_hold_key(IOPCIDevice *pci) {
    if (!pci) return 0u;
    const uint64_t regId = pci->getRegistryEntryID();
    return regId ? regId : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pci));
}

// Terminate only our own pure-IOService GarnetBootFramebufferHold placeholder on
// the specific PCI provider; never call terminate() on Apple's IONDRVFramebuffer
// (IOFramebuffer::stop traps on early boot).
void terminate_boot_fb_hold_on_pci(IOPCIDevice *pci, bool triggerRematch) {
    if (!pci) return;
    OSIterator *it = pci->getChildIterator(gIOServicePlane);
    if (!it) return;
    IOService *hold = nullptr;
    while (OSObject *obj = it->getNextObject()) {
        IOService *svc = OSDynamicCast(IOService, obj);
        if (!svc) continue;
        if (svc->metaCast("GarnetBootFramebufferHold") != nullptr) {
            svc->retain();
            hold = svc;
            break;
        }
    }
    it->release();
    if (hold) {
        RDNA4LOG("bootkc-latebind: releasing GarnetBootFramebufferHold placeholder on PCI provider");
        (void)hold->terminate(kIOServiceRequired | kIOServiceSynchronous);
        hold->release();
        if (triggerRematch) {
            pci->registerService();
        }
    }
}

void release_boot_fb_hold(GarnetDriver *driver, bool triggerRematch) {
    ensure_lb_lock();
    if (gState.lock) {
        IOLockLock(gState.lock);
        gState.holdTracker.release_global();
        if (driver && driver->pci()) {
            (void)gState.holdTracker.release_pci(pci_hold_key(driver->pci()));
        }
        IOLockUnlock(gState.lock);
    }
    __atomic_store_n(&gState.holdReleased, 1u, __ATOMIC_RELEASE);
    if (!driver) return;
    terminate_boot_fb_hold_on_pci(driver->pci(), triggerRematch);
}

void publish_primary_fb_personality(GarnetDriver *driver) {
    if (__atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) != 0u ||
        !__atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE) ||
        !gIOCatalogue) {
        return;
    }
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gState.personalityPublished, &expected, 1u,
                                     false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }

    release_boot_fb_hold(driver, /*triggerRematch=*/false);

    OSDictionary *dict = OSDictionary::withCapacity(8u);
    OSNumber *scoreNum = OSNumber::withNumber(200000ULL, 32u);
    OSArray *arr = OSArray::withCapacity(1u);
    const bool built =
        dict && scoreNum && arr &&
        set_dict_str(dict, "CFBundleIdentifier", "org.garnet.driver") &&
        set_dict_str(dict, "IOClass", "AMDGarnetPrimaryFramebuffer") &&
        set_dict_str(dict, "IOMatchCategory", "IOFramebuffer") &&
        set_dict_str(dict, "IOPCIPrimaryMatch", GARNET_IOPCI_PRIMARY_MATCH) &&
        dict->setObject("IOProbeScore", scoreNum) &&
        set_dict_str(dict, "IOProviderClass", "IOPCIDevice") &&
        set_dict_str(dict, "device_type", "display") &&
        arr->setObject(dict);

    bool added = false;
    if (built) {
        added = gIOCatalogue->addDrivers(arr, /*doNubMatching=*/true);
    }
    if (arr) arr->release();
    if (scoreNum) scoreNum->release();
    if (dict) dict->release();

    RDNA4LOG("bootkc-latebind: published AMDGarnetPrimaryFramebuffer personality -> %s",
             added ? "matched" : "failed");
}

void publish_latebind_outcome(GarnetDriver *driver, LateBindStatus st, bool compiledLateBind, uint32_t waitMs) {
    if (st == LateBindStatus::kOk) {
        RDNA4LOG("bootkc-latebind: ARMED (slide=%#llx, mode=%s, wait_ms=%u)",
                 static_cast<unsigned long long>(gState.slide),
                 compiledLateBind ? "active" : "diagnostic", waitMs);
        if (driver) {
            driver->setProperty("Garnet,BootKCLateBind",
                                compiledLateBind ? "armed" : "diagnostic-ok");
        }
        return;
    }
    RDNA4LOG("bootkc-latebind: FAIL-CLOSED (%s, wait_ms=%u) — registering zero late-bound classes",
             status_name(st), waitMs);
    if (driver) driver->setProperty("Garnet,BootKCLateBind", status_name(st));
}

void latebind_worker_main(void *arg, wait_result_t) {
    GarnetDriver *driver = static_cast<GarnetDriver *>(arg);
    const uint64_t tStartNs = lb_now_ns();
    uint32_t lastDemandMs = 0u;
    bool firstIter = true;
    bool prevGfxResident = (lookup_metaclass("IOFramebuffer") != nullptr);
    bool compiled = false;
    LateBindStatus finalSt = LateBindStatus::kTimedOut;

    IOLockLock(gState.lock);
    compiled = gState.compiledLateBind;
    IOLockUnlock(gState.lock);

    for (;;) {
        if (__atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) != 0u) {
            finalSt = LateBindStatus::kTimedOut;
            break;
        }
        const uint32_t elapsed = lb_elapsed_ms(tStartNs);
        if (firstIter) {
            firstIter = false;
            const bool needGfx0 = (lookup_metaclass("IOFramebuffer") == nullptr);
            const bool needAcc0 = (lookup_metaclass("IOGraphicsAccelerator2") == nullptr);
            if (needGfx0 || needAcc0) {
                demand_load_syskc_families(needGfx0, needAcc0);
                lastDemandMs = elapsed;
            }
        }
        const bool gfxNow = (lookup_metaclass("IOFramebuffer") != nullptr);
        const bool accNow = (lookup_metaclass("IOGraphicsAccelerator2") != nullptr);
        const bool gfxJustArrived = (!prevGfxResident && gfxNow && !accNow);
        prevGfxResident = gfxNow;

        LateBindStatus attemptSt = LateBindStatus::kMissingSymbol;
        if (gfxNow && accNow) {
            IOLockLock(gState.lock);
            if (!gState.armed && __atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) == 0u) {
                attemptSt = resolve_and_verify_syskc(compiled, /*requestDemandLoad=*/false);
                if (attemptSt == LateBindStatus::kOk) gState.status = attemptSt;
            } else if (gState.armed) {
                attemptSt = LateBindStatus::kOk;
            }
            IOLockUnlock(gState.lock);
        }

        const RetryDecision dec = evaluate_retry_step(attemptSt, elapsed, lastDemandMs, gfxJustArrived);
        if (dec.action == RetryAction::kDone ||
            dec.action == RetryAction::kFailClosed ||
            dec.action == RetryAction::kTimeout) {
            finalSt = dec.terminalStatus;
            break;
        }

        if (dec.requestDemandLoad) {
            demand_load_syskc_families(!gfxNow, !accNow);
            lastDemandMs = elapsed;
        }

        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(dec.sleepMs, kMillisecondScale, &deadline);
        IOLockLock(gState.lock);
        if (__atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) == 0u) {
            (void)IOLockSleepDeadline(gState.lock, &gState.wakeEvent, deadline, THREAD_UNINT);
        }
        IOLockUnlock(gState.lock);
    }

    if (finalSt == LateBindStatus::kOk && compiled &&
        __atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) == 0u) {
        garnet_webkit::retry_deferred(driver);
        publish_primary_fb_personality(driver);
    } else if (compiled) {
        if (__atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) == 0u) {
            garnet_webkit::retry_deferred(driver);
        }
        release_boot_fb_hold(driver, /*triggerRematch=*/true);
    }

    const uint32_t totalWaitMs = lb_elapsed_ms(tStartNs);
    IOLockLock(gState.lock);
    gState.status = finalSt;
    gState.workerRunning = 0u;
    IOLockWakeup(gState.lock, &gState.doneEvent, false);
    IOLockUnlock(gState.lock);

    if (__atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) == 0u) {
        publish_latebind_outcome(driver, finalSt, compiled, totalWaitMs);
    }
    if (driver) driver->release();
}

} // anonymous namespace

bool on_driver_ready(GarnetDriver *driver) {
    uint32_t bootArgVal = 0u;
    const bool argPresent = PE_parse_boot_argn("garnet-bootkc", &bootArgVal, sizeof(bootArgVal));
    const bool compiledLateBind = (GARNET_BOOTKC_LATEBIND != 0);

    if (!bootkc_latebind_active(compiledLateBind, argPresent, bootArgVal)) {
        gState.status = LateBindStatus::kDisabled;
        if (driver) driver->setProperty("Garnet,BootKCLateBind", "disabled");
        if (compiledLateBind) {
            release_boot_fb_hold(driver, /*triggerRematch=*/true);
        }
        return true;
    }

    ensure_lb_lock();
    if (!gState.lock) {
        gState.status = LateBindStatus::kReadFailed;
        if (driver) driver->setProperty("Garnet,BootKCLateBind", status_name(gState.status));
        if (compiledLateBind) {
            release_boot_fb_hold(driver, /*triggerRematch=*/true);
        }
        return !compiledLateBind;
    }

    bool spawnWorker = false;
    IOLockLock(gState.lock);
    __atomic_store_n(&gState.stopping, 0u, __ATOMIC_RELEASE);
    gState.compiledLateBind = compiledLateBind;
    if (!gState.attempted) {
        // Always defer OSKextLoadKextWithIdentifier, OSMetaClass::preModLoad/postModLoad,
        // and IOCatalogue::addDrivers off GarnetDriver::start() onto the worker thread so
        // IOPCIDevice matching and XNU sKextLock never invert.
        gState.attempted = true;
        gState.status = LateBindStatus::kWaitingSysKC;
        gState.workerRunning = 1u;
        spawnWorker = true;
    }
    const LateBindStatus st = gState.status;
    IOLockUnlock(gState.lock);

    if (spawnWorker) {
        RDNA4LOG("bootkc-latebind: deferring until IOGraphicsFamily + IOAcceleratorFamily2 load (timeout=%u ms)",
                 kDeferredTimeoutMs);
        if (driver) {
            driver->setProperty("Garnet,BootKCLateBind", status_name(LateBindStatus::kWaitingSysKC));
            driver->retain();
        }
        thread_t th = nullptr;
        const kern_return_t kr = kernel_thread_start(&latebind_worker_main, driver, &th);
        if (kr != KERN_SUCCESS) {
            IOLockLock(gState.lock);
            gState.status = LateBindStatus::kMissingSymbol;
            gState.workerRunning = 0u;
            IOLockWakeup(gState.lock, &gState.doneEvent, false);
            IOLockUnlock(gState.lock);
            if (compiledLateBind) {
                release_boot_fb_hold(driver, /*triggerRematch=*/true);
            }
            if (driver) driver->release();
            publish_latebind_outcome(driver, LateBindStatus::kMissingSymbol, compiledLateBind, 0u);
            return !compiledLateBind;
        }
        thread_deallocate(th);
        return true;
    }

    if (st == LateBindStatus::kWaitingSysKC) {
        return true;
    }
    publish_latebind_outcome(driver, st, compiledLateBind, 0u);
    return (st == LateBindStatus::kOk) || !compiledLateBind;
}

bool wait_until_settled(uint32_t maxWaitMs, LateBindStatus *outStatus) {
    if (!gState.lock) {
        if (outStatus) *outStatus = gState.status;
        return true;
    }
    const uint64_t t0 = lb_now_ns();
    IOLockLock(gState.lock);
    while (gState.workerRunning != 0u && __atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) == 0u) {
        const uint32_t spent = lb_elapsed_ms(t0);
        if (spent >= maxWaitMs) break;
        const uint32_t rem = maxWaitMs - spent;
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(rem < 250u ? rem : 250u, kMillisecondScale, &deadline);
        (void)IOLockSleepDeadline(gState.lock, &gState.doneEvent, deadline, THREAD_UNINT);
    }
    const bool settled = (gState.workerRunning == 0u);
    if (outStatus) *outStatus = gState.status;
    IOLockUnlock(gState.lock);
    return settled;
}

void on_driver_stop() {
    __atomic_store_n(&gState.stopping, 1u, __ATOMIC_RELEASE);
    if (!gState.lock) {
        __atomic_store_n(&gState.armed, false, __ATOMIC_RELEASE);
        return;
    }
    IOLockLock(gState.lock);
    IOLockWakeup(gState.lock, &gState.wakeEvent, false);
    if (gState.workerRunning != 0u) {
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(1500u, kMillisecondScale, &deadline);
        while (gState.workerRunning != 0u) {
            if (IOLockSleepDeadline(gState.lock, &gState.doneEvent, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
                break;
            }
        }
    }
    __atomic_store_n(&gState.armed, false, __ATOMIC_RELEASE);
    if (gState.workerRunning == 0u) {
        gState.attempted = false;
        gState.ddcSupported = false;
        gState.status = LateBindStatus::kDisabled;
        __atomic_store_n(&gState.personalityPublished, 0u, __ATOMIC_RELEASE);
    }
    IOLockWakeup(gState.lock, &gState.doneEvent, false);
    IOLockUnlock(gState.lock);
}

const char *runtime_status_string() {
    if (!gState.lock) return status_name(gState.status);
    IOLockLock(gState.lock);
    const LateBindStatus st = gState.status;
    IOLockUnlock(gState.lock);
    return status_name(st);
}

bool ddc_supported() {
    return __atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE) && gState.ddcSupported;
}

bool parent_fb_start(void *self, IOService *provider) {
    if (!gState.fbParentVt) return false;
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbSlots.start];
    return fn ? reinterpret_cast<FbStartFn>(fn)(self, provider) : false;
}

void parent_fb_stop(void *self, IOService *provider) {
    if (!gState.fbParentVt) return;
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbSlots.stop];
    if (fn) reinterpret_cast<FbStopFn>(fn)(self, provider);
}

void parent_fb_free(void *self) {
    if (!gState.fbParentVt) return;
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbSlots.free];
    if (fn) reinterpret_cast<FbFreeFn>(fn)(self);
}

IOReturn parent_fb_message(void *self, uint32_t type, IOService *provider, void *argument) {
    if (!gState.fbParentVt) return kIOReturnUnsupported;
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbSlots.message];
    return fn ? reinterpret_cast<FbMessageFn>(fn)(self, type, provider, argument)
              : kIOReturnUnsupported;
}

IOReturn parent_fb_set_properties(void *self, OSObject *properties) {
    if (!gState.fbParentVt) return kIOReturnUnsupported;
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbSlots.setProperties];
    return fn ? reinterpret_cast<FbSetPropsFn>(fn)(self, properties) : kIOReturnUnsupported;
}

IOReturn parent_fb_validate_detailed_timing(void *self, void *description, uint64_t descripSize) {
    if (!gState.fbParentVt) return kIOReturnUnsupported;
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbSlots.validateTiming];
    return fn ? reinterpret_cast<FbValidateTimingFn>(fn)(self, description, descripSize)
              : kIOReturnUnsupported;
}

IOReturn parent_fb_set_detailed_timings(void *self, OSArray *array) {
    if (!gState.fbParentVt) return kIOReturnUnsupported;
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbSlots.setDetailedTimings];
    return fn ? reinterpret_cast<FbSetDetailedTimingsFn>(fn)(self, array) : kIOReturnUnsupported;
}

IOReturn parent_fb_set_attribute(void *self, uint32_t attribute, uintptr_t value) {
    if (!gState.fbParentVt) return kIOReturnUnsupported;
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbSlots.setAttribute];
    return fn ? reinterpret_cast<FbSetAttrFn>(fn)(self, attribute, value) : kIOReturnUnsupported;
}

IOReturn parent_fb_get_attribute(void *self, uint32_t attribute, uintptr_t *value) {
    if (!gState.fbParentVt) return kIOReturnUnsupported;
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbSlots.getAttribute];
    return fn ? reinterpret_cast<FbGetAttrFn>(fn)(self, attribute, value) : kIOReturnUnsupported;
}

IOReturn parent_fb_set_attribute_for_connection(void *self, int32_t connectIndex,
                                                uint32_t attribute, uintptr_t value) {
    if (!gState.fbParentVt) return kIOReturnUnsupported;
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbSlots.setAttrForConn];
    return fn ? reinterpret_cast<FbSetAttrConnFn>(fn)(self, connectIndex, attribute, value)
              : kIOReturnUnsupported;
}

IOReturn parent_fb_get_attribute_for_connection(void *self, int32_t connectIndex,
                                                uint32_t attribute, uintptr_t *value) {
    if (!gState.fbParentVt) return kIOReturnUnsupported;
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbSlots.getAttrForConn];
    return fn ? reinterpret_cast<FbGetAttrConnFn>(fn)(self, connectIndex, attribute, value)
              : kIOReturnUnsupported;
}

IOReturn parent_fb_handle_event(void *self, int event, void *info) {
    return gState.fbHandleEvent ? gState.fbHandleEvent(self, event, info) : kIOReturnUnsupported;
}

bool parent_fb_convert_cursor_image(void *self, void *cursorImage, void *desc, void *info) {
    if (!gState.fbParentVt || !gState.hasFbConvertCursorSlot ||
        gState.fbConvertCursorSlot >= gState.fbNSlots) {
        return false;
    }
    const uintptr_t fn = gState.fbParentVt[kVtableHeaderPtrs + gState.fbConvertCursorSlot];
    using ConvFn = bool (*)(void *, void *, void *, void *);
    return fn ? reinterpret_cast<ConvFn>(fn)(self, cursorImage, desc, info) : false;
}

IOService *create_late_i2c_interface(uint32_t headIndex, uint64_t interfaceId, bool isDp) {
    if (headIndex >= rdna4ddc::kMaxHeads ||
        !__atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE) ||
        !gState.ddcSupported ||
        !gState.i2cLeafMeta) {
        return nullptr;
    }
    OSObject *raw = gState.i2cLeafMeta->alloc();
    if (!raw) return nullptr;
    IOService *svc = reinterpret_cast<IOService *>(raw);
    if (!svc->init()) {
        svc->release();
        return nullptr;
    }
    LateI2CExtra *ext = late_i2c_extra(svc);
    ext->headIndex   = headIndex;
    ext->isDp        = isDp ? 1u : 0u;
    ext->interfaceId = interfaceId;
    svc->setProperty(kIOI2CBusTypeKey,
                     static_cast<unsigned long long>(isDp ? kIOI2CBusTypeDisplayPort : kIOI2CBusTypeI2C),
                     32u);
    svc->setProperty(kIOI2CTransactionTypesKey,
                     static_cast<unsigned long long>(isDp ? 0x1Fu : 0x0Fu), 32u);
    svc->setProperty(kIOI2CSupportedCommFlagsKey,
                     static_cast<unsigned long long>(kIOI2CUseSubAddressCommFlag), 32u);
    return svc;
}

bool register_late_i2c_interface(IOService *i2cObj, uint64_t interfaceId) {
    if (!i2cObj || !gState.ddcSupported || !gState.i2cRegisterFn) return false;
    return gState.i2cRegisterFn(i2cObj, interfaceId);
}

IOService *create_late_display_param_handler(uint32_t headIndex) {
    if (headIndex >= rdna4ddc::kMaxHeads ||
        !__atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE) ||
        !gState.ddcSupported ||
        !gState.paramLeafMeta) {
        return nullptr;
    }
    OSObject *raw = gState.paramLeafMeta->alloc();
    if (!raw) return nullptr;
    IOService *svc = reinterpret_cast<IOService *>(raw);
    if (!svc->init()) {
        svc->release();
        return nullptr;
    }
    LateParamHandlerExtra *ext = late_param_extra(svc);
    ext->headIndex = headIndex;
    ext->pad       = 0u;
    return svc;
}

bool late_display_add_parameter(OSDictionary *params, const OSSymbol *paramName,
                                int32_t minVal, int32_t maxVal) {
    if (!params || !paramName ||
        !__atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE) ||
        !gState.ddcSupported ||
        !gState.dispAddParamFn) {
        return false;
    }
    return gState.dispAddParamFn(params, paramName, minVal, maxVal);
}

bool late_display_set_parameter(OSDictionary *params, const OSSymbol *paramName,
                                int32_t value) {
    if (!params || !paramName ||
        !__atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE) ||
        !gState.ddcSupported ||
        !gState.dispSetParamFn) {
        return false;
    }
    return gState.dispSetParamFn(params, paramName, value);
}

const OSSymbol *late_display_key(DisplayKeyId key) {
    const uint32_t idx = static_cast<uint32_t>(key);
    if (idx >= kDisplayKeyCount ||
        !__atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE) ||
        !gState.ddcSupported) {
        return nullptr;
    }
    const OSSymbol * const *slot = gState.displayKeyPtrs[idx];
    return slot ? __atomic_load_n(slot, __ATOMIC_ACQUIRE) : nullptr;
}

const OSMetaClass *primary_fb_metaclass() {
    return gState.fbLeafMeta;
}

void release_boot_fb_hold_for_pci(IOPCIDevice *pci, bool triggerRematch) {
#if GARNET_BOOTKC_LATEBIND
    if (!pci) return;
    ensure_lb_lock();
    const uint64_t key = pci_hold_key(pci);
    if (gState.lock) {
        IOLockLock(gState.lock);
        (void)gState.holdTracker.release_pci(key);
        IOLockUnlock(gState.lock);
    } else {
        __atomic_store_n(&gState.holdReleased, 1u, __ATOMIC_RELEASE);
    }
    terminate_boot_fb_hold_on_pci(pci, triggerRematch);
#else
    (void)pci;
    (void)triggerRematch;
#endif
}

bool is_boot_fb_hold_released_for_pci(IOPCIDevice *pci) {
    if (__atomic_load_n(&gState.holdReleased, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE)) {
        return true;
    }
    const uint64_t key = pci_hold_key(pci);
    ensure_lb_lock();
    if (!gState.lock) return false;
    IOLockLock(gState.lock);
    const bool released = gState.holdTracker.is_released(
        key, __atomic_load_n(&gState.armed, __ATOMIC_ACQUIRE));
    IOLockUnlock(gState.lock);
    return released;
}

HoldWatchdogAction evaluate_boot_fb_hold_watchdog(IOPCIDevice *pci, bool holdStopping) {
    const bool published = (__atomic_load_n(&gState.personalityPublished, __ATOMIC_ACQUIRE) != 0u);
    const bool released = is_boot_fb_hold_released_for_pci(pci);
    const bool stopping = holdStopping || (__atomic_load_n(&gState.stopping, __ATOMIC_ACQUIRE) != 0u);
    return hold_watchdog_decide(published, released, stopping);
}

} // namespace garnet_latebind

#if GARNET_BOOTKC_LATEBIND
class GarnetBootFramebufferHold : public IOService {
    OSDeclareDefaultStructors(GarnetBootFramebufferHold)
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

private:
    static void watchdogCallback(thread_call_param_t p0, thread_call_param_t p1);

    thread_call_t fWatchdog { nullptr };
    IOPCIDevice  *fPci { nullptr };
    uint32_t      fWatchdogArmed { 0u };
    uint32_t      fStopping { 0u };
};

OSDefineMetaClassAndStructors(GarnetBootFramebufferHold, IOService)

void GarnetBootFramebufferHold::watchdogCallback(thread_call_param_t p0, thread_call_param_t) {
    auto *self = static_cast<GarnetBootFramebufferHold *>(p0);
    if (!self) return;

    const bool hadRef = (__atomic_exchange_n(&self->fWatchdogArmed, 0u, __ATOMIC_ACQ_REL) != 0u);
    const bool holdStopping = (__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE) != 0u);
    IOPCIDevice *pci = self->fPci;

    if (pci &&
        garnet_latebind::evaluate_boot_fb_hold_watchdog(pci, holdStopping) ==
            garnet_latebind::HoldWatchdogAction::kReleaseToIondrv) {
        self->setProperty("Garnet,BootFbHold", "watchdog-released");
        RDNA4LOG("bootkc-latebind: GarnetBootFramebufferHold self-watchdog expired after %u ms — releasing to IONDRV",
                 garnet_latebind::kBootFbHoldDeadlineMs);
        garnet_latebind::release_boot_fb_hold_for_pci(pci, /*triggerRematch=*/true);
    }

    if (hadRef) {
        self->release();
    }
}

IOService *GarnetBootFramebufferHold::probe(IOService *provider, SInt32 *score) {
    uint32_t v = 1u;
    if (PE_parse_boot_argn("garnet", &v, sizeof(v)) && v == 0u) return nullptr;
    v = 1u;
    if (PE_parse_boot_argn("garnet-disp", &v, sizeof(v)) && v == 0u) return nullptr;
    v = 1u;
    if (PE_parse_boot_argn("garnet-bootkc", &v, sizeof(v)) && v == 0u) return nullptr;
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;
    if (pci->getProperty("Garnet,TeardownQuarantined")) return nullptr;
    if (!garnet_probe_admit_pci(pci, "GarnetBootFramebufferHold::probe")) return nullptr;
    if (garnet_latebind::is_boot_fb_hold_released_for_pci(pci)) return nullptr;
    return IOService::probe(provider, score);
}

bool GarnetBootFramebufferHold::start(IOService *provider) {
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || garnet_latebind::is_boot_fb_hold_released_for_pci(pci)) return false;

    fWatchdog = thread_call_allocate(&GarnetBootFramebufferHold::watchdogCallback, this);
    if (!fWatchdog) {
        RDNA4LOG("bootkc-latebind: GarnetBootFramebufferHold failed to allocate self-watchdog; declining hold");
        return false;
    }

    if (!IOService::start(provider)) {
        thread_call_free(fWatchdog);
        fWatchdog = nullptr;
        return false;
    }

    fPci = pci;
    fPci->retain();
    __atomic_store_n(&fStopping, 0u, __ATOMIC_RELEASE);
    setProperty("Garnet,BootFbHold", true);

    AbsoluteTime deadline = 0;
    clock_interval_to_deadline(garnet_latebind::kBootFbHoldDeadlineMs, kMillisecondScale, &deadline);
    retain();
    __atomic_store_n(&fWatchdogArmed, 1u, __ATOMIC_RELEASE);
    (void)thread_call_enter_delayed(fWatchdog, deadline);

    RDNA4LOG("bootkc-latebind: GarnetBootFramebufferHold guarding IOFramebuffer slot on PCI provider (watchdog=%u ms)",
             garnet_latebind::kBootFbHoldDeadlineMs);
    return true;
}

void GarnetBootFramebufferHold::stop(IOService *provider) {
    __atomic_store_n(&fStopping, 1u, __ATOMIC_RELEASE);
    if (fWatchdog && thread_call_cancel(fWatchdog)) {
        if (__atomic_exchange_n(&fWatchdogArmed, 0u, __ATOMIC_ACQ_REL) != 0u) {
            release();
        }
    }
    IOService::stop(provider);
}

void GarnetBootFramebufferHold::free() {
    if (fWatchdog) {
        (void)thread_call_cancel(fWatchdog);
        thread_call_free(fWatchdog);
        fWatchdog = nullptr;
    }
    if (fPci) {
        fPci->release();
        fPci = nullptr;
    }
    IOService::free();
}
#endif

