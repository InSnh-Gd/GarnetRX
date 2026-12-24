/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_system.m - See gm_native_system.h.
 */
#import "gm_native_system.h"

#import <Metal/Metal.h>
#import <objc/message.h>
#include <os/log.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "../core/gm_gate_policy.h"

static void gm_native_log(os_log_type_t type, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void gm_native_log(os_log_type_t type, const char *format, ...) {
    if (!os_log_type_enabled(OS_LOG_DEFAULT, type)) return;
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    os_log_with_type(OS_LOG_DEFAULT, type, "GarnetMetal: %{public}s", text);
}

/* The shared files below log and look up properties through these names. */
#define RDNA4LOG(...) gm_native_log(OS_LOG_TYPE_INFO, __VA_ARGS__)
#define RDNA4LOG_WARN(...) gm_native_log(OS_LOG_TYPE_ERROR, __VA_ARGS__)
#define RDNA4_DNR(cls) \
    - (void)doesNotRecognizeSelector:(SEL)sel { \
        RDNA4LOG_WARN("%s: unrecognized selector -%s", #cls, sel_getName(sel)); \
        [super doesNotRecognizeSelector:sel]; \
    }
#define garnet_getenv getenv

static id rdna4x_prop(id obj, const char *name) {
    SEL sel = sel_registerName(name);
    return [obj respondsToSelector:sel] ? ((id (*)(id, SEL))objc_msgSend)(obj, sel) : nil;
}

static BOOL rdna4_is_ws(void) {
    return geteuid() == 88 && strcmp(getprogname(), "WindowServer") == 0;
}

static void (*g_gpu_drain)(void);
void gm_native_set_gpu_drain(void (*drain)(void)) { g_gpu_drain = drain; }

static void rdna4gl_drain_queues(void) {
    if (g_gpu_drain) g_gpu_drain();
}

static void rdna4gl_signal_event(id ev, uint64_t val) {
    if ([ev conformsToProtocol:@protocol(MTLSharedEvent)]) ((id<MTLSharedEvent>)ev).signaledValue = val;
}

#include "../garnet_ca_sw_compat.h"
#include "../garnet_coredisplay_compat.h"
#include "../garnet_gl_surface_bridge.h"
#include "../garnet_glir_runtime.h"

NSData *gm_native_function_air(id function) { return garnet_fn_bitcode_data(function); }

id gm_native_new_gl_drawable(void) {
    rdna4_gl_surfaces_install();
    return [GarnetGLDrawable new];
}

int gm_native_gl_surface_mode(uint32_t sid, unsigned long long *mode, unsigned *width, unsigned *height) {
    return rdna4gl_surface_mode(sid, mode, width, height);
}

/* ---- Kernel driver check ---- */

static bool registry_number(io_registry_entry_t entry, CFStringRef key, int64_t *out) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!value) return false;
    bool ok = false;
    if (CFGetTypeID(value) == CFNumberGetTypeID()) {
        ok = CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, out);
    } else if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
        *out = CFBooleanGetValue((CFBooleanRef)value);
        ok = true;
    }
    CFRelease(value);
    return ok;
}

bool gm_native_kernel_compatible(io_service_t accelerator) {
    int64_t build = -1, displayActive = 0, pipeScanout = 0;
    if (accelerator) {
        (void)registry_number(accelerator, CFSTR("Garnet,KextBuild"), &build);
        (void)registry_number(accelerator, CFSTR("Garnet,DisplayActive"), &displayActive);
        (void)registry_number(accelerator, CFSTR("Garnet,DisplayPipeScanout"), &pipeScanout);
    }
    const bool known = build >= 0 && build <= UINT32_MAX;
    if (gm_gate_kext_build_compatible(known, known ? (uint32_t)build : 0u, rdna4_is_ws(),
                                      displayActive == 1, pipeScanout == 1))
        return true;
    RDNA4LOG_WARN("kernel driver build %lld is too old (needs %u); update the kernel extensions",
                  (long long)build, GM_GRNT_MIN_KEXT_BUILD);
    return false;
}

/* ---- Video codecs ---- */

/* The video library sits next to the bundle's executable and opens its own decode device. */
static void attach_video_codecs(void) {
    if (!gm_gate_video_bridge_allowed(rdna4_is_ws(), (uint32_t)geteuid(), getprogname(),
                                      getenv("GARNET_VT"), getenv("GARNET_NO_VT")))
        return;
    Dl_info self;
    if (!dladdr((const void *)&attach_video_codecs, &self) || !self.dli_fname) return;
    NSString *path = [[@(self.dli_fname) stringByDeletingLastPathComponent]
        stringByAppendingPathComponent:@"libgarnetvt.dylib"];
    if (access(path.fileSystemRepresentation, R_OK) != 0) return;
    void *library = dlopen(path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    void (*attach)(void) = library ? (void (*)(void))dlsym(library, "garnet_vt_attach_standalone_v1") : NULL;
    if (attach) {
        attach();
    } else {
        RDNA4LOG_WARN("video codecs unavailable: %s", dlerror() ?: "unknown error");
        if (library) dlclose(library);
    }
}

void gm_native_system_attach(io_service_t accelerator) {
    if (rdna4_is_ws()) {
        (void)rdna4_ca_sw_compat();
        rdna4_coredisplay_compat(accelerator);
        return;
    }
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        attach_video_codecs();
        rdna4_gl_surfaces_install();
    });
}
