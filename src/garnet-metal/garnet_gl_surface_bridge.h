/*
 * GarnetGLDrawable and the SkyLight surface hooks that let OpenGL contexts present
 * through IOSurfaces this process owns. Each Metal backend includes this once, after defining
 *   static void rdna4gl_drain_queues(void);                wait for submitted GPU work
 *   static void rdna4gl_signal_event(id ev, uint64_t val);  signal a shared event from the CPU
 * and the logging, window-server and responder helpers it already uses.
 */
#ifndef GARNET_GL_SURFACE_BRIDGE_H
#define GARNET_GL_SURFACE_BRIDGE_H

#include "garnet_gl_surface_pure.h"
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#if defined(__x86_64__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

static rdna4gl_table rdna4_gl_surfaces;
static pthread_mutex_t g_glSurfMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_glTabOnce = PTHREAD_ONCE_INIT;
static _Atomic bool g_glHooksInstalled = false;

static void rdna4gl_table_init_once(void) {
    rdna4gl_init(&rdna4_gl_surfaces);
}

static void rdna4gl_release_retired(void *retired[RDNA4GL_NUM_BUFFERS], unsigned n) {
    for (unsigned i = 0u; i < n; ++i) {
        if (retired[i]) CFRelease((IOSurfaceRef)retired[i]);
    }
}

static bool rdna4gl_ensure_buffers_locked(rdna4gl_slot *slot,
                                          void *retired[RDNA4GL_NUM_BUFFERS],
                                          unsigned *retiredCount) {
    if (retiredCount) *retiredCount = 0u;
    if (!slot || !slot->active || !slot->width || !slot->height) return false;
    if (!rdna4gl_needs_buffer(slot, 0u) && !rdna4gl_needs_buffer(slot, 1u)) return true;
    const uint32_t fourcc = slot->fourcc ? slot->fourcc : 0x42475241u;
    const uint32_t bpp = (slot->bpp == 8u) ? 8u : 4u;
    const size_t rowBytes = rdna4gl_aligned_row_bytes_bpp(slot->width, bpp);
    if (!rowBytes || rowBytes > SIZE_MAX / (size_t)slot->height) return false;
    const size_t allocSize = rowBytes * (size_t)slot->height;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(slot->width),
        (id)kIOSurfaceHeight: @(slot->height),
        (id)kIOSurfaceBytesPerElement: @(bpp),
        (id)kIOSurfacePixelFormat: @(fourcc),
        (id)kIOSurfaceBytesPerRow: @(rowBytes),
        (id)kIOSurfaceAllocSize: @(allocSize),
    };
    IOSurfaceRef b0 = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    IOSurfaceRef b1 = b0 ? IOSurfaceCreate((__bridge CFDictionaryRef)props) : NULL;
    if (!b0 || !b1) {
        if (b0) CFRelease(b0);
        if (b1) CFRelease(b1);
        return false;
    }
    rdna4gl_install_buffers(slot, (void *)b0, (void *)b1, retired, retiredCount);
    return true;
}

static void rdna4gl_destroy_local_surface(uint64_t conn) {
    if (!conn) return;
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    pthread_mutex_lock(&g_glSurfMu);
    (void)rdna4gl_destroy(&rdna4_gl_surfaces, conn, retired, &nret);
    pthread_mutex_unlock(&g_glSurfMu);
    rdna4gl_release_retired(retired, nret);
}

#if defined(__x86_64__)
typedef kern_return_t (*rdna4gl_create_fn)(io_service_t, uint32_t, uint32_t, uint64_t *);
typedef kern_return_t (*rdna4gl_destroy_fn)(uint64_t);
typedef kern_return_t (*rdna4gl_control_fn)(uint64_t, uint32_t, uint32_t, uint32_t *);
typedef kern_return_t (*rdna4gl_shape_fn)(uint64_t, const void *, uint32_t, uint32_t);
typedef kern_return_t (*rdna4gl_scale_fn)(uint64_t, uint32_t, const void *);
typedef kern_return_t (*rdna4gl_wait_fn)(uint64_t);

static _Atomic(rdna4gl_create_fn) rdna4gl_original_create;
static _Atomic(rdna4gl_destroy_fn) rdna4gl_original_destroy;
static _Atomic(rdna4gl_control_fn) rdna4gl_original_control;
static _Atomic(rdna4gl_shape_fn) rdna4gl_original_shape;
static _Atomic(rdna4gl_scale_fn) rdna4gl_original_scale;
static _Atomic(rdna4gl_wait_fn) rdna4gl_original_wait;

static kern_return_t rdna4gl_create_surface(io_service_t accel, uint32_t sid, uint32_t options, uint64_t *out) {
    if (!accel || !IOObjectConformsTo(accel, "GarnetAccelerator")) {
        rdna4gl_create_fn original = atomic_load_explicit(&rdna4gl_original_create, memory_order_acquire);
        return original ? original(accel, sid, options, out) : kIOReturnBadArgument;
    }
    (void)options;
    pthread_once(&g_glTabOnce, rdna4gl_table_init_once);
    pthread_mutex_lock(&g_glSurfMu);
    const int created = rdna4gl_create(&rdna4_gl_surfaces, sid, out);
    pthread_mutex_unlock(&g_glSurfMu);
    return created ? KERN_SUCCESS : kIOReturnNoResources;
}

static kern_return_t rdna4gl_destroy_surface(uint64_t connect) {
    if (!rdna4gl_is_connect(connect)) {
        rdna4gl_destroy_fn original = atomic_load_explicit(&rdna4gl_original_destroy, memory_order_acquire);
        return original ? original(connect) : kIOReturnBadArgument;
    }
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    pthread_mutex_lock(&g_glSurfMu);
    (void)rdna4gl_destroy(&rdna4_gl_surfaces, connect, retired, &nret);
    pthread_mutex_unlock(&g_glSurfMu);
    rdna4gl_release_retired(retired, nret);
    return KERN_SUCCESS;
}

static kern_return_t rdna4gl_surface_control(uint64_t connect, uint32_t cmd, uint32_t arg, uint32_t *out) {
    if (!rdna4gl_is_connect(connect)) {
        rdna4gl_control_fn original = atomic_load_explicit(&rdna4gl_original_control, memory_order_acquire);
        return original ? original(connect, cmd, arg, out) : kIOReturnBadArgument;
    }
    if (out) *out = 0u;
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    IOSurfaceRef surface = NULL;
    pthread_mutex_lock(&g_glSurfMu);
    if (cmd == RDNA4GL_CTRL_GET_BUFFER) {
        rdna4gl_slot *slot = rdna4gl_find_by_connect(&rdna4_gl_surfaces, connect);
        (void)rdna4gl_ensure_buffers_locked(slot, retired, &nret);
    }
    void *buffer = rdna4gl_control_buffer(&rdna4_gl_surfaces, connect, cmd, arg);
    if (buffer) surface = (IOSurfaceRef)CFRetain((CFTypeRef)buffer);
    pthread_mutex_unlock(&g_glSurfMu);
    rdna4gl_release_retired(retired, nret);
    if (surface) {
        mach_port_t port = IOSurfaceCreateMachPort(surface);
        if (out) *out = port;
        else if (port != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), port);
        CFRelease(surface);
    }
    return KERN_SUCCESS;
}

static kern_return_t rdna4gl_surface_set_shape(uint64_t connect, const void *region, uint32_t options, uint32_t index) {
    if (!rdna4gl_is_connect(connect)) {
        rdna4gl_shape_fn original = atomic_load_explicit(&rdna4gl_original_shape, memory_order_acquire);
        return original ? original(connect, region, options, index) : kIOReturnBadArgument;
    }
    (void)options;
    (void)index;
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    pthread_mutex_lock(&g_glSurfMu);
    (void)rdna4gl_set_shape(&rdna4_gl_surfaces, connect, region, region ? 12u : 0u, retired, &nret);
    pthread_mutex_unlock(&g_glSurfMu);
    rdna4gl_release_retired(retired, nret);
    return KERN_SUCCESS;
}

static kern_return_t rdna4gl_set_scale(uint64_t connect, uint32_t options, const void *scale) {
    if (!rdna4gl_is_connect(connect)) {
        rdna4gl_scale_fn original = atomic_load_explicit(&rdna4gl_original_scale, memory_order_acquire);
        return original ? original(connect, options, scale) : kIOReturnBadArgument;
    }
    return KERN_SUCCESS;
}

static kern_return_t rdna4gl_wait_surface(uint64_t connect) {
    if (!rdna4gl_is_connect(connect)) {
        rdna4gl_wait_fn original = atomic_load_explicit(&rdna4gl_original_wait, memory_order_acquire);
        return original ? original(connect) : kIOReturnBadArgument;
    }
    rdna4gl_drain_queues();
    return KERN_SUCCESS;
}

static bool rdna4gl_writable_slot(uintptr_t slot, vm_prot_t *old_protection, mach_port_t *object) {
    mach_vm_address_t address = (mach_vm_address_t)slot;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t regionObject = MACH_PORT_NULL;
    if (mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                       (vm_region_info_t)&info, &count, &regionObject) != KERN_SUCCESS ||
        (mach_vm_address_t)slot < address || sizeof(uintptr_t) > address + size - (mach_vm_address_t)slot ||
        !(info.protection & VM_PROT_READ)) {
        if (regionObject != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), regionObject);
        return false;
    }
    *old_protection = info.protection;
    *object = regionObject;
    return true;
}

static bool rdna4gl_patch_slot(uintptr_t slot, void *original, void *replacement) {
    vm_prot_t oldProtection = 0;
    mach_port_t object = MACH_PORT_NULL;
    if (!rdna4gl_writable_slot(slot, &oldProtection, &object)) return false;
    uintptr_t current = 0;
    memcpy(&current, (const void *)slot, sizeof(current));
    if ((void *)current == replacement) {
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        return true;
    }
    if ((void *)current != original) {
        if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
        return false;
    }
    const vm_size_t pageSize = (vm_size_t)getpagesize();
    const mach_vm_address_t page = (mach_vm_address_t)slot & ~((mach_vm_address_t)pageSize - 1u);
    bool ok = false;
    if (mach_vm_protect(mach_task_self(), page, pageSize, FALSE,
                        oldProtection | VM_PROT_WRITE | VM_PROT_COPY) == KERN_SUCCESS) {
        const uintptr_t value = (uintptr_t)replacement;
        __atomic_store_n((uintptr_t *)slot, value, __ATOMIC_RELEASE);
        (void)mach_vm_protect(mach_task_self(), page, pageSize, FALSE, oldProtection);
        ok = true;
    }
    if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    return ok;
}

static bool rdna4gl_patch_import(const struct mach_header_64 *header, void *original, void *replacement) {
    if (!header || !original || !replacement) return false;
    unsigned patched = 0u;
    unsigned long sectionSize = 0;
    const uint8_t *stubs = (const uint8_t *)getsectiondata(header, "__TEXT", "__stubs", &sectionSize);
    if (stubs) {
        for (unsigned long offset = 0; offset + 6u <= sectionSize; offset += 6u) {
            if (stubs[offset] != 0xffu || stubs[offset + 1u] != 0x25u) continue;
            int32_t displacement = 0;
            memcpy(&displacement, stubs + offset + 2u, sizeof(displacement));
            const uintptr_t slot = (uintptr_t)(stubs + offset + 6u + displacement);
            if (rdna4gl_patch_slot(slot, original, replacement)) patched++;
        }
    }
    static const char *const kPtrSegs[][2] = {
        { "__DATA_CONST", "__got" },
        { "__DATA",       "__got" },
        { "__DATA",       "__la_symbol_ptr" },
        { "__DATA_CONST", "__la_symbol_ptr" },
        { "__DATA",       "__nl_symbol_ptr" },
        { "__DATA_CONST", "__nl_symbol_ptr" },
    };
    for (unsigned s = 0u; s < (unsigned)(sizeof(kPtrSegs) / sizeof(kPtrSegs[0])); ++s) {
        unsigned long tblSize = 0;
        const uint8_t *tbl = (const uint8_t *)getsectiondata(header, kPtrSegs[s][0], kPtrSegs[s][1], &tblSize);
        if (!tbl) continue;
        for (unsigned long offset = 0; offset + sizeof(uintptr_t) <= tblSize; offset += sizeof(uintptr_t)) {
            uintptr_t current = 0;
            memcpy(&current, tbl + offset, sizeof(current));
            if (((void *)current == original || (void *)current == replacement) &&
                rdna4gl_patch_slot((uintptr_t)(tbl + offset), original, replacement)) {
                patched++;
            }
        }
    }
    return patched > 0u;
}
#endif

static void rdna4_gl_surfaces_install(void) {
    if (rdna4_is_ws()) return;
    pthread_once(&g_glTabOnce, rdna4gl_table_init_once);
#if !defined(__x86_64__)
    return;
#else
    if (atomic_load_explicit(&g_glHooksInstalled, memory_order_acquire)) return;
    static pthread_mutex_t installMutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&installMutex);
    if (atomic_load_explicit(&g_glHooksInstalled, memory_order_acquire)) {
        pthread_mutex_unlock(&installMutex);
        return;
    }
    const struct mach_header_64 *skyLight = NULL;
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char *name = _dyld_get_image_name(i);
        if (name && strstr(name, "/SkyLight.framework/")) {
            skyLight = (const struct mach_header_64 *)_dyld_get_image_header(i);
            break;
        }
    }
    if (!skyLight) {
        pthread_mutex_unlock(&installMutex);
        return;
    }
    static const char *const names[6] = {
        "IOAccelDestroySurface",
        "IOAccelSurfaceControl",
        "IOAccelSetSurfaceFramebufferShape",
        "IOAccelSetSurfaceScale",
        "IOAccelWaitForSurface",
        "IOAccelCreateSurface",
    };
    void *const replacements[6] = {
        (void *)rdna4gl_destroy_surface,
        (void *)rdna4gl_surface_control,
        (void *)rdna4gl_surface_set_shape,
        (void *)rdna4gl_set_scale,
        (void *)rdna4gl_wait_surface,
        (void *)rdna4gl_create_surface,
    };
    void *ioaHandle = NULL;
    void *originals[6] = { NULL };
    for (unsigned i = 0; i < 6u; ++i) {
        originals[i] = dlsym(RTLD_DEFAULT, names[i]);
        if (!originals[i]) {
            if (!ioaHandle) {
                ioaHandle = dlopen("/System/Library/PrivateFrameworks/IOAccelerator.framework/IOAccelerator",
                                   RTLD_LAZY | RTLD_NOLOAD);
                if (!ioaHandle) {
                    ioaHandle = dlopen("/System/Library/PrivateFrameworks/IOAccelerator.framework/IOAccelerator",
                                       RTLD_LAZY);
                }
            }
            if (ioaHandle) originals[i] = dlsym(ioaHandle, names[i]);
        }
    }
    atomic_store_explicit(&rdna4gl_original_destroy, (rdna4gl_destroy_fn)originals[0], memory_order_release);
    atomic_store_explicit(&rdna4gl_original_control, (rdna4gl_control_fn)originals[1], memory_order_release);
    atomic_store_explicit(&rdna4gl_original_shape, (rdna4gl_shape_fn)originals[2], memory_order_release);
    atomic_store_explicit(&rdna4gl_original_scale, (rdna4gl_scale_fn)originals[3], memory_order_release);
    atomic_store_explicit(&rdna4gl_original_wait, (rdna4gl_wait_fn)originals[4], memory_order_release);
    atomic_store_explicit(&rdna4gl_original_create, (rdna4gl_create_fn)originals[5], memory_order_release);

    /* Patch the 5 consumer hooks before IOAccelCreateSurface so no synthetic connect token
     * can ever reach an unpatched kernel IOAccel surface entry point. */
    bool consumersOk = true;
    for (unsigned i = 0; i < 5u; ++i) {
        if (!originals[i] || !rdna4gl_patch_import(skyLight, originals[i], replacements[i])) {
            RDNA4LOG_WARN("GL surface bridge: failed to hook SkyLight import %s", names[i]);
            consumersOk = false;
            break;
        }
    }
    if (consumersOk && originals[5] && rdna4gl_patch_import(skyLight, originals[5], replacements[5])) {
        atomic_store_explicit(&g_glHooksInstalled, true, memory_order_release);
        RDNA4LOG("GL surface bridge: hooked 6 SkyLight IOAccel surface imports");
    } else if (consumersOk) {
        RDNA4LOG_WARN("GL surface bridge: failed to hook SkyLight import %s", names[5]);
    }
    pthread_mutex_unlock(&installMutex);
#endif
}

@interface GarnetGLDrawable : NSObject {
    uint64_t _conn;
    uint32_t _sid;
    unsigned _w;
    unsigned _h;
    unsigned long long _mode;
    uint32_t _colorDepthMode;
    uint32_t _scaleOptions;
    unsigned _scaledW;
    unsigned _scaledH;
    int32_t _swapInterval;
    int32_t _swapLimit;
    uint32_t _swapRect[4];
    BOOL _ownsConn;
}
@end

@implementation GarnetGLDrawable

- (instancetype)init {
    self = [super init];
    return self;
}

- (void)dealloc {
    if (_ownsConn && _conn) rdna4gl_destroy_local_surface(_conn);
}

- (int)setDrawableSurface:(unsigned)surface
                     mode:(unsigned long long)mode
           colorDepthMode:(unsigned long long)colorDepth
                     face:(unsigned)face
                    level:(unsigned)level
                 volatile:(unsigned)vol
              fixedSource:(unsigned)fixedSrc
             scaleOptions:(unsigned)scaleOpts
              scaledWidth:(unsigned)scaledW
             scaledHeight:(unsigned)scaledH {
    (void)face; (void)level; (void)vol; (void)fixedSrc;
    if (!rdna4_is_ws()) rdna4_gl_surfaces_install();
    if (_ownsConn && _conn) {
        rdna4gl_destroy_local_surface(_conn);
        _conn = 0ull;
        _ownsConn = NO;
    }
    _sid = surface;
    _mode = mode;
    _colorDepthMode = (uint32_t)colorDepth;
    _scaleOptions = scaleOpts;
    _scaledW = scaledW;
    _scaledH = scaledH;
    if (scaledW && scaledH) {
        _w = scaledW;
        _h = scaledH;
    }
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    pthread_once(&g_glTabOnce, rdna4gl_table_init_once);
    pthread_mutex_lock(&g_glSurfMu);
    rdna4gl_slot *slot = _sid ? rdna4gl_find_by_sid(&rdna4_gl_surfaces, _sid) : NULL;
    if (slot) {
        _conn = slot->connect;
        _ownsConn = NO;
        slot->mode = mode;
        slot->scale_options = scaleOpts;
        slot->swap_interval = _swapInterval;
        slot->swap_limit = _swapLimit;
        memcpy(slot->swap_rect, _swapRect, sizeof(slot->swap_rect));
        rdna4gl_set_color_depth(slot, _colorDepthMode, retired, &nret);
        if (slot->width && slot->height) {
            _w = slot->width;
            _h = slot->height;
        } else if (_w && _h) {
            void *ret2[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
            unsigned n2 = 0u;
            int16_t reg[6] = { 1, 0, 0, 0, (int16_t)_w, (int16_t)_h };
            (void)rdna4gl_set_shape(&rdna4_gl_surfaces, _conn, reg, sizeof(reg), ret2, &n2);
            for (unsigned k = 0u; k < n2 && nret < RDNA4GL_NUM_BUFFERS; ++k) retired[nret++] = ret2[k];
        }
    } else if (_sid && !atomic_load_explicit(&g_glHooksInstalled, memory_order_acquire)) {
        /* Headless/unit-test fallback when SkyLight is absent; live WindowServer paths wait for
         * SkyLight's IOAccelCreateSurface hook so both sides share one table slot and IOSurface pair. */
        uint64_t fresh = 0ull;
        if (rdna4gl_create(&rdna4_gl_surfaces, _sid, &fresh)) {
            _conn = fresh;
            _ownsConn = YES;
            rdna4gl_slot *ns = rdna4gl_find_by_connect(&rdna4_gl_surfaces, _conn);
            if (ns) {
                ns->mode = mode;
                ns->scale_options = scaleOpts;
                ns->swap_interval = _swapInterval;
                ns->swap_limit = _swapLimit;
                memcpy(ns->swap_rect, _swapRect, sizeof(ns->swap_rect));
                rdna4gl_set_color_depth(ns, _colorDepthMode, retired, &nret);
            }
            if (_w && _h) {
                void *ret2[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
                unsigned n2 = 0u;
                int16_t reg[6] = { 1, 0, 0, 0, (int16_t)_w, (int16_t)_h };
                (void)rdna4gl_set_shape(&rdna4_gl_surfaces, _conn, reg, sizeof(reg), ret2, &n2);
                for (unsigned k = 0u; k < n2 && nret < RDNA4GL_NUM_BUFFERS; ++k) retired[nret++] = ret2[k];
            }
        }
    }
    pthread_mutex_unlock(&g_glSurfMu);
    rdna4gl_release_retired(retired, nret);
    return 0;
}

- (BOOL)setSize:(unsigned)w height:(unsigned)h {
    if (!w || !h) return NO;
    _w = w; _h = h;
    pthread_once(&g_glTabOnce, rdna4gl_table_init_once);
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    pthread_mutex_lock(&g_glSurfMu);
    if (!_conn) {
        static _Atomic uint32_t g_nextSid = 1u;
        _sid = atomic_fetch_add_explicit(&g_nextSid, 1u, memory_order_relaxed);
        if (rdna4gl_create(&rdna4_gl_surfaces, _sid, &_conn)) {
            _ownsConn = YES;
        }
    }
    int16_t region[6] = { 1, 0, 0, 0, (int16_t)w, (int16_t)h };
    BOOL ok = (_conn && rdna4gl_set_shape(&rdna4_gl_surfaces, _conn, region, sizeof(region), retired, &nret))
        ? YES : NO;
    pthread_mutex_unlock(&g_glSurfMu);
    rdna4gl_release_retired(retired, nret);
    return ok;
}

- (int)getSurfaceMode:(unsigned long long *)mode width:(unsigned *)width
               height:(unsigned *)height forId:(uint32_t)sid {
    pthread_once(&g_glTabOnce, rdna4gl_table_init_once);
    pthread_mutex_lock(&g_glSurfMu);
    rdna4gl_slot *slot = sid ? rdna4gl_find_by_sid(&rdna4_gl_surfaces, sid)
                             : (_sid ? rdna4gl_find_by_sid(&rdna4_gl_surfaces, _sid)
                                     : rdna4gl_find_by_connect(&rdna4_gl_surfaces, _conn));
    if (!slot) {
        pthread_mutex_unlock(&g_glSurfMu);
        return -1;
    }
    if (mode) *mode = _mode;
    if (width) *width = slot->width;
    if (height) *height = slot->height;
    pthread_mutex_unlock(&g_glSurfMu);
    return 0;
}

- (IOSurfaceRef)lookupIOSurfaceAtIndex:(unsigned long long)index {
    if (index >= RDNA4GL_NUM_BUFFERS) return NULL;
    pthread_once(&g_glTabOnce, rdna4gl_table_init_once);
    IOSurfaceRef result = NULL;
    void *retired[RDNA4GL_NUM_BUFFERS] = { NULL, NULL };
    unsigned nret = 0u;
    pthread_mutex_lock(&g_glSurfMu);
    rdna4gl_slot *slot = _sid ? rdna4gl_find_by_sid(&rdna4_gl_surfaces, _sid)
                              : rdna4gl_find_by_connect(&rdna4_gl_surfaces, _conn);
    if (slot && rdna4gl_ensure_buffers_locked(slot, retired, &nret) && slot->buffers[index]) {
        result = (IOSurfaceRef)CFRetain((CFTypeRef)slot->buffers[index]);
    }
    pthread_mutex_unlock(&g_glSurfMu);
    rdna4gl_release_retired(retired, nret);
    return result;
}

- (unsigned)width {
    pthread_once(&g_glTabOnce, rdna4gl_table_init_once);
    pthread_mutex_lock(&g_glSurfMu);
    rdna4gl_slot *slot = _sid ? rdna4gl_find_by_sid(&rdna4_gl_surfaces, _sid)
                              : rdna4gl_find_by_connect(&rdna4_gl_surfaces, _conn);
    unsigned out = (slot && slot->width) ? slot->width : _w;
    pthread_mutex_unlock(&g_glSurfMu);
    return out;
}

- (unsigned)height {
    pthread_once(&g_glTabOnce, rdna4gl_table_init_once);
    pthread_mutex_lock(&g_glSurfMu);
    rdna4gl_slot *slot = _sid ? rdna4gl_find_by_sid(&rdna4_gl_surfaces, _sid)
                              : rdna4gl_find_by_connect(&rdna4_gl_surfaces, _conn);
    unsigned out = (slot && slot->height) ? slot->height : _h;
    pthread_mutex_unlock(&g_glSurfMu);
    return out;
}

- (unsigned)surfaceWidth { return [self width]; }
- (unsigned)surfaceHeight { return [self height]; }
- (int)clearDrawable {
    if (_ownsConn && _conn) rdna4gl_destroy_local_surface(_conn);
    _sid = 0u;
    _conn = 0ull;
    _ownsConn = NO;
    return 0;
}
- (int)setSwapInterval:(int)interval limit:(int)limit {
    _swapInterval = (interval < 0) ? 0 : interval;
    _swapLimit = (limit < 0) ? 0 : limit;
    if (_conn) {
        pthread_mutex_lock(&g_glSurfMu);
        rdna4gl_slot *slot = rdna4gl_find_by_connect(&rdna4_gl_surfaces, _conn);
        if (slot) {
            slot->swap_interval = _swapInterval;
            slot->swap_limit = _swapLimit;
        }
        pthread_mutex_unlock(&g_glSurfMu);
    }
    return 0;
}

- (int)setSwapRectX:(unsigned)x y:(unsigned)y w:(unsigned)w h:(unsigned)h {
    _swapRect[0] = x;
    _swapRect[1] = y;
    _swapRect[2] = w;
    _swapRect[3] = h;
    if (_conn) {
        pthread_mutex_lock(&g_glSurfMu);
        rdna4gl_slot *slot = rdna4gl_find_by_connect(&rdna4_gl_surfaces, _conn);
        if (slot) memcpy(slot->swap_rect, _swapRect, sizeof(slot->swap_rect));
        pthread_mutex_unlock(&g_glSurfMu);
    }
    return 0;
}
- (unsigned long long)windowMode { return _mode; }
- (void)present { rdna4gl_drain_queues(); }

- (int)signalSharedEvent:(id)ev value:(unsigned long long)val operation:(unsigned long long)op {
    (void)op;
    rdna4gl_drain_queues();
    if (ev) rdna4gl_signal_event(ev, val);
    return 0;
}

RDNA4_DNR(GarnetGLDrawable)

@end

/* Size of a client surface by its window-server ID; -1 when this process has not created it. */
static int rdna4gl_surface_mode(uint32_t sid, unsigned long long *mode, unsigned *width, unsigned *height) {
    pthread_once(&g_glTabOnce, rdna4gl_table_init_once);
    pthread_mutex_lock(&g_glSurfMu);
    rdna4gl_slot *slot = sid ? rdna4gl_find_by_sid(&rdna4_gl_surfaces, sid) : NULL;
    if (!slot) {
        pthread_mutex_unlock(&g_glSurfMu);
        return -1;
    }
    if (mode) *mode = 0ull;
    if (width) *width = slot->width;
    if (height) *height = slot->height;
    pthread_mutex_unlock(&g_glSurfMu);
    return 0;
}

#endif
