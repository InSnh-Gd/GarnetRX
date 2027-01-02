// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFramebufferInternal.hpp: Private shared globals & helpers
// across the 6 decomposed AMDGarnetPrimaryFramebuffer translation units.

#ifndef GarnetPrimaryFramebufferInternal_hpp
#define GarnetPrimaryFramebufferInternal_hpp

#include "GarnetPrimaryFramebuffer.hpp"

#include <kern/clock.h>
#include "GarnetDriver.hpp"
#include "syskc_latebind.hpp"
#include "dcn/dcn41_ddc_pad_pure.h"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn_audio_pure.h"
#include "dcn/dcn_hdr_refwhite.hpp"

namespace garnet_primary_fb_internal {

extern volatile uint32_t            gSystemTransitionsBlocked;

struct PrimaryLeaseHolder {
    uint64_t ownerId { 0ull };
    uint64_t token   { 0ull };

    explicit PrimaryLeaseHolder(uint64_t owner = 0ull) : ownerId(owner) {}

    bool ensure() {
        if (token != 0ull) return true;
        if (rdna4displaytxn::covers(rdna4peer::kLeaseLocalDisplay, ownerId)) return true;
        rdna4displaytxn::exclusive_wait(true);
        for (uint32_t retry = 0u; retry < 80u; ++retry) {
            uint64_t tok = 0ull;
            if (rdna4displaytxn::begin(rdna4peer::kLeaseLocalDisplay, ownerId, &tok)) {
                token = tok;
                rdna4displaytxn::exclusive_wait(false);
                return true;
            }
            IOSleep(1);
        }
        rdna4displaytxn::exclusive_wait(false);
        return false;
    }

    void release() {
        if (token != 0ull) {
            rdna4displaytxn::end(token);
            token = 0ull;
        }
    }

    ~PrimaryLeaseHolder() { release(); }
    PrimaryLeaseHolder(const PrimaryLeaseHolder &) = delete;
    PrimaryLeaseHolder &operator=(const PrimaryLeaseHolder &) = delete;
};

struct PrimaryHwCookie {
    GarnetDriver                  *drv { nullptr };
    const rdna4aux::ActiveOutput  *out { nullptr };
    const char                    *tag { "primaryfb" };
    uint32_t                       maxDispClkKhz { 0u };
    uint32_t                       maxDppClkKhz  { 0u };
    PrimaryLeaseHolder            *lease         { nullptr };
};

AMDGarnetPrimaryFramebuffer *retain_primary_fb();
AMDGarnetPrimaryFramebuffer *retain_primary_fb_for_driver(GarnetDriver *driver);
AMDGarnetPrimaryFramebuffer *retain_primary_fb_for_gpu(uint32_t gpuIdx);
uint64_t                     fb_now_ns();
rdna4modeset::Hw             make_modeset_hw(PrimaryHwCookie *cookie);
rdna4ddcpad::DdcPadHw        make_ddc_pad_hw(PrimaryHwCookie *cookie);
rdna4audio::AudioHw          make_audio_hw(PrimaryHwCookie *cookie);
rdna4det::Hw                 make_det_hw(PrimaryHwCookie *cookie);
void                         query_max_display_clocks(GarnetDriver *drv,
                                                      uint32_t *maxDispKhz,
                                                      uint32_t *maxDppKhz);
void                         notify_late_display_available(GarnetDriver *drv);

#if GARNET_BOOTKC_LATEBIND
inline bool fbSuperStart(AMDGarnetPrimaryFramebuffer *self, IOService *provider) {
    return garnet_latebind::parent_fb_start(self, provider);
}
inline void fbSuperStop(AMDGarnetPrimaryFramebuffer *self, IOService *provider) {
    garnet_latebind::parent_fb_stop(self, provider);
}
inline void fbSuperFree(AMDGarnetPrimaryFramebuffer *self) {
    garnet_latebind::parent_fb_free(self);
}
inline void fbSuperSystemWillShutdown(AMDGarnetPrimaryFramebuffer *self, IOOptionBits specifier) {
    self->IOService::systemWillShutdown(specifier);
}
inline IOReturn fbSuperMessage(AMDGarnetPrimaryFramebuffer *self, UInt32 type,
                               IOService *provider, void *argument) {
    return garnet_latebind::parent_fb_message(self, type, provider, argument);
}
inline IOReturn fbSuperSetProperties(AMDGarnetPrimaryFramebuffer *self, OSObject *properties) {
    return garnet_latebind::parent_fb_set_properties(self, properties);
}
inline IOReturn fbSuperValidateDetailedTiming(AMDGarnetPrimaryFramebuffer *self,
                                              void *description, IOByteCount descripSize) {
    return garnet_latebind::parent_fb_validate_detailed_timing(self, description, descripSize);
}
inline IOReturn fbSuperSetDetailedTimings(AMDGarnetPrimaryFramebuffer *self, OSArray *array) {
    return garnet_latebind::parent_fb_set_detailed_timings(self, array);
}
inline IOReturn fbSuperSetAttribute(AMDGarnetPrimaryFramebuffer *self,
                                    IOSelect attribute, uintptr_t value) {
    return garnet_latebind::parent_fb_set_attribute(self, attribute, value);
}
inline IOReturn fbSuperGetAttribute(AMDGarnetPrimaryFramebuffer *self,
                                    IOSelect attribute, uintptr_t *value) {
    return garnet_latebind::parent_fb_get_attribute(self, attribute, value);
}
inline IOReturn fbSuperSetAttributeForConnection(AMDGarnetPrimaryFramebuffer *self,
                                                 IOIndex connectIndex,
                                                 IOSelect attribute, uintptr_t value) {
    return garnet_latebind::parent_fb_set_attribute_for_connection(
        self, connectIndex, attribute, value);
}
inline IOReturn fbSuperGetAttributeForConnection(AMDGarnetPrimaryFramebuffer *self,
                                                 IOIndex connectIndex,
                                                 IOSelect attribute, uintptr_t *value) {
    return garnet_latebind::parent_fb_get_attribute_for_connection(
        self, connectIndex, attribute, value);
}
inline IOReturn fbParentHandleEvent(AMDGarnetPrimaryFramebuffer *self, int event, void *info) {
    return garnet_latebind::parent_fb_handle_event(self, event, info);
}
inline bool fbParentConvertCursorImage(AMDGarnetPrimaryFramebuffer *self, void *cursorImage,
                                       IOHardwareCursorDescriptor *desc, IOHardwareCursorInfo *info) {
    return garnet_latebind::parent_fb_convert_cursor_image(self, cursorImage, desc, info);
}
inline AMDGarnetPrimaryFramebuffer *castPrimaryFb(OSObject *target) {
    const OSMetaClass *mc = garnet_latebind::primary_fb_metaclass();
    return (target && mc)
               ? reinterpret_cast<AMDGarnetPrimaryFramebuffer *>(
                     OSMetaClassBase::safeMetaCast(target, mc))
               : nullptr;
}
#else
struct SuperAccess {
    static bool start(AMDGarnetPrimaryFramebuffer *self, IOService *p) { return self->IOFramebuffer::start(p); }
    static void stop(AMDGarnetPrimaryFramebuffer *self, IOService *p) { self->IOFramebuffer::stop(p); }
    static void free(AMDGarnetPrimaryFramebuffer *self) { self->IOFramebuffer::free(); }
    static void systemWillShutdown(AMDGarnetPrimaryFramebuffer *self, IOOptionBits s) { self->IOFramebuffer::systemWillShutdown(s); }
    static IOReturn message(AMDGarnetPrimaryFramebuffer *self, UInt32 t, IOService *p, void *a) { return self->IOFramebuffer::message(t, p, a); }
    static IOReturn setProperties(AMDGarnetPrimaryFramebuffer *self, OSObject *p) { return self->IOFramebuffer::setProperties(p); }
    static IOReturn validateDetailedTiming(AMDGarnetPrimaryFramebuffer *self, void *d, IOByteCount sz) { return self->IOFramebuffer::validateDetailedTiming(d, sz); }
    static IOReturn setDetailedTimings(AMDGarnetPrimaryFramebuffer *self, OSArray *a) { return self->IOFramebuffer::setDetailedTimings(a); }
    static IOReturn setAttribute(AMDGarnetPrimaryFramebuffer *self, IOSelect a, uintptr_t v) { return self->IOFramebuffer::setAttribute(a, v); }
    static IOReturn getAttribute(AMDGarnetPrimaryFramebuffer *self, IOSelect a, uintptr_t *v) { return self->IOFramebuffer::getAttribute(a, v); }
    static IOReturn setAttributeForConnection(AMDGarnetPrimaryFramebuffer *self, IOIndex c, IOSelect a, uintptr_t v) { return self->IOFramebuffer::setAttributeForConnection(c, a, v); }
    static IOReturn getAttributeForConnection(AMDGarnetPrimaryFramebuffer *self, IOIndex c, IOSelect a, uintptr_t *v) { return self->IOFramebuffer::getAttributeForConnection(c, a, v); }
    static IOReturn handleEvent(AMDGarnetPrimaryFramebuffer *self, int ev, void *info) { return self->IOFramebuffer::handleEvent(ev, info); }
    static bool convertCursorImage(AMDGarnetPrimaryFramebuffer *self, void *img, IOHardwareCursorDescriptor *d, IOHardwareCursorInfo *i) { return self->IOFramebuffer::convertCursorImage(img, d, i); }
};
inline bool fbSuperStart(AMDGarnetPrimaryFramebuffer *self, IOService *provider) {
    return SuperAccess::start(self, provider);
}
inline void fbSuperStop(AMDGarnetPrimaryFramebuffer *self, IOService *provider) {
    SuperAccess::stop(self, provider);
}
inline void fbSuperFree(AMDGarnetPrimaryFramebuffer *self) {
    SuperAccess::free(self);
}
inline void fbSuperSystemWillShutdown(AMDGarnetPrimaryFramebuffer *self, IOOptionBits specifier) {
    SuperAccess::systemWillShutdown(self, specifier);
}
inline IOReturn fbSuperMessage(AMDGarnetPrimaryFramebuffer *self, UInt32 type,
                               IOService *provider, void *argument) {
    return SuperAccess::message(self, type, provider, argument);
}
inline IOReturn fbSuperSetProperties(AMDGarnetPrimaryFramebuffer *self, OSObject *properties) {
    return SuperAccess::setProperties(self, properties);
}
inline IOReturn fbSuperValidateDetailedTiming(AMDGarnetPrimaryFramebuffer *self,
                                              void *description, IOByteCount descripSize) {
    return SuperAccess::validateDetailedTiming(self, description, descripSize);
}
inline IOReturn fbSuperSetDetailedTimings(AMDGarnetPrimaryFramebuffer *self, OSArray *array) {
    return SuperAccess::setDetailedTimings(self, array);
}
inline IOReturn fbSuperSetAttribute(AMDGarnetPrimaryFramebuffer *self,
                                    IOSelect attribute, uintptr_t value) {
    return SuperAccess::setAttribute(self, attribute, value);
}
inline IOReturn fbSuperGetAttribute(AMDGarnetPrimaryFramebuffer *self,
                                    IOSelect attribute, uintptr_t *value) {
    return SuperAccess::getAttribute(self, attribute, value);
}
inline IOReturn fbSuperSetAttributeForConnection(AMDGarnetPrimaryFramebuffer *self,
                                                 IOIndex connectIndex,
                                                 IOSelect attribute, uintptr_t value) {
    return SuperAccess::setAttributeForConnection(self, connectIndex, attribute, value);
}
inline IOReturn fbSuperGetAttributeForConnection(AMDGarnetPrimaryFramebuffer *self,
                                                 IOIndex connectIndex,
                                                 IOSelect attribute, uintptr_t *value) {
    return SuperAccess::getAttributeForConnection(self, connectIndex, attribute, value);
}
inline IOReturn fbParentHandleEvent(AMDGarnetPrimaryFramebuffer *self, int event, void *info) {
    return SuperAccess::handleEvent(self, event, info);
}
inline bool fbParentConvertCursorImage(AMDGarnetPrimaryFramebuffer *self, void *cursorImage,
                                       IOHardwareCursorDescriptor *desc, IOHardwareCursorInfo *info) {
    return SuperAccess::convertCursorImage(self, cursorImage, desc, info);
}
inline AMDGarnetPrimaryFramebuffer *castPrimaryFb(OSObject *target) {
    return OSDynamicCast(AMDGarnetPrimaryFramebuffer, target);
}
#endif

} // namespace garnet_primary_fb_internal

#endif /* GarnetPrimaryFramebufferInternal_hpp */
