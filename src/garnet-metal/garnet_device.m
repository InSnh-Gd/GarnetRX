/*
 * garnet_device.m - Production GarnetDevice Metal 2/3/4 ObjC ABI shell,
 * GarnetGLDrawable SkyLight surface bridge, live hardware-keyed MSL cache,
 * and complete MTLDevice / MTLDeviceSPI factory & capability surface.
 */
#include "garnet_metal_internal.h"
#include "garnet_resources_internal.h"
#include "core/gm_nocopy_bounds.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_shaders_internal.h"
#include "garnet_arguments_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_mesh_internal.h"
#include "garnet_io_internal.h"
#include "garnet_logstate.h"
#include "garnet_sparse_internal.h"
#include "garnet_glir_bridge.h"
#include "garnet_gl_surface_pure.h"
#include "garnet_ca_sw_compat.h"
#include "garnet_coredisplay_compat.h"
#include "garnet_system_profile.h"
#include "garnet_gather_caps.h"
#include "garnet_mtl4_ml.h"
#include <ctype.h>
#include <dlfcn.h>
#include <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#if defined(__x86_64__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#endif
#include <pthread.h>
#include <unistd.h>

GARNET_INTERNAL_EXTERN BOOL rdna4_mtl4_commands_available(NSError * _Nullable * _Nullable error);
GARNET_INTERNAL_EXTERN VkResult rdna4_drain_queue_bounded(VkQueue q, int queueKind, uint64_t budgetNs);

/* Immutable pre-open RADV argument-limit snapshot; populated once before Vulkan open. */
GARNET_INTERNAL rdna4_argument_limit_snapshot RDNA4ALS;
static dispatch_once_t rdna4_argument_limit_once;
GARNET_INTERNAL _Atomic int rdna4_argument_limit_full_open_state;

static const char *rdna4_argument_limit_state_name(rdna4_argument_limit_state state) {
    switch (state) {
    case RDNA4_ARGUMENT_LIMIT_STATE_READY: return "ready";
    case RDNA4_ARGUMENT_LIMIT_STATE_UNAVAILABLE: return "unavailable";
    default: return "uninitialized";
    }
}

static const rdna4_radv_darwin_host_facts_v1 *rdna4_argument_limit_host_facts(
    const rdna4dc_native_memory *nativeMemory,
    rdna4_radv_darwin_host_facts_v1 *facts) {
    memset(facts, 0, sizeof(*facts));
    facts->struct_size = sizeof(*facts);
    if (!rdna4dc_native_memory_valid(nativeMemory) || !nativeMemory->pool)
        return NULL;
    facts->valid_flags = RDNA4_RADV_DARWIN_FACT_VRAM_BYTES;
    facts->vram_bytes = nativeMemory->pool;
    return facts;
}

GARNET_INTERNAL void rdna4_argument_limit_prepare(const rdna4dc_native_memory *nativeMemory) {
    dispatch_once(&rdna4_argument_limit_once, ^{
        NSBundle *b = [NSBundle bundleForClass:[GarnetDevice class]];
        NSString *resPath = b.resourcePath ? [b.resourcePath stringByAppendingPathComponent:@"libvulkan_radeon.dylib"] : nil;
        NSString *fwPath = b.privateFrameworksPath ? [b.privateFrameworksPath stringByAppendingPathComponent:@"libvulkan_radeon.dylib"] : nil;
        NSString *path = (resPath.length && access(resPath.fileSystemRepresentation, R_OK) == 0)
            ? resPath : (fwPath ?: @"libvulkan_radeon.dylib");
        rdna4_argument_limit_policy policy = rdna4_argument_limit_default_policy();
        rdna4_radv_darwin_host_facts_v1 facts;
        const rdna4_radv_darwin_host_facts_v1 *factsInput =
            rdna4_argument_limit_host_facts(nativeMemory, &facts);
        rdna4_argument_limit_result result = rdna4_argument_limit_snapshot_init_from_path(
            &RDNA4ALS, path.fileSystemRepresentation, factsInput, &policy);
        RDNA4LOG("argument limits: source %s (result %d), export=%u ABI=%u limit=%u",
                 rdna4_argument_limit_state_name(RDNA4ALS.state), result,
                 RDNA4ALS.export_present, RDNA4ALS.result_abi_version,
                 RDNA4ALS.public_sampler_limit);
    });
}

#if __has_include(<Metal/MTL4Archive.h>)
GARNET_INTERNAL_EXTERN id _Nullable rdna4_mtl4_archive_new(id device, NSURL * _Nullable url,
                                                           NSError * _Nullable * _Nullable error) API_AVAILABLE(macos(26.0));
#endif

GARNET_INTERNAL_EXTERN void garnet_metalfx_install(void);

typedef struct {
    unsigned int major;
    unsigned int minor;
    unsigned int patch;
} GMTargetArchVersion;

/* Non-Apple synthetic target architecture IDs so MTLLoader slice lookup fails cleanly
 * instead of aborting when -targetDeviceArchitecture is queried on a discrete GPU. */
#define GM_TARGET_ARCH_CPUTYPE  0x47524E54u
#define GM_TARGET_ARCH_SUBTYPE  0x00000001u

/* ---- GarnetGLDrawable & SkyLight Surface Bridge ---- */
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

static void rdna4gl_drain_queues(void) {
    if (!RDNA4R.ok || !RDNA4R.dev) return;
    const uint64_t dl = rdna4_now() + gm_azero_drain_budget_ns(rdna4_is_ws() ? true : false);
    if (RDNA4R.q != VK_NULL_HANDLE) {
        (void)rdna4_drain_queue_bounded(RDNA4R.q, 0, gm_deadline_remaining_ns(rdna4_now(), dl));
    }
    if (RDNA4R.asyncComputeOn && RDNA4R.coreDev.compute_q != VK_NULL_HANDLE) {
        (void)rdna4_drain_queue_bounded(RDNA4R.coreDev.compute_q, 1, gm_deadline_remaining_ns(rdna4_now(), dl));
    }
    if (RDNA4R.coreDev.async_transfer_on &&
        RDNA4R.coreDev.transfer_q != VK_NULL_HANDLE &&
        RDNA4R.coreDev.transfer_q != RDNA4R.q &&
        RDNA4R.coreDev.transfer_q != RDNA4R.coreDev.compute_q) {
        (void)rdna4_drain_queue_bounded(RDNA4R.coreDev.transfer_q, 2, gm_deadline_remaining_ns(rdna4_now(), dl));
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
    if (ev && rdna4_event_is_shared(ev)) {
        rdna4_event_set_value(ev, val);
    }
    return 0;
}

RDNA4_DNR(GarnetGLDrawable)

@end

/* ---- IORegistry Identity & MSL Cache Helpers ---- */
static NSString *gm_query_ioreg_model_name(uint32_t port) {
    if (!port) return nil;
    CFTypeRef prop = IORegistryEntrySearchCFProperty(
        (io_registry_entry_t)port, kIOServicePlane, CFSTR("model"),
        kCFAllocatorDefault, kIORegistryIterateParents);
    if (!prop) return nil;
    NSString *name = nil;
    if (CFGetTypeID(prop) == CFStringGetTypeID()) {
        name = [(__bridge NSString *)prop copy];
    } else if (CFGetTypeID(prop) == CFDataGetTypeID()) {
        NSData *d = (__bridge NSData *)prop;
        if (d.length) {
            size_t slen = strnlen((const char *)d.bytes, d.length);
            if (slen) name = [[NSString alloc] initWithBytes:d.bytes length:slen encoding:NSUTF8StringEncoding];
        }
    }
    CFRelease(prop);
    return name;
}

static BOOL gm_query_ioreg_native_memory(uint32_t port, rdna4dc_native_memory *out) {
    if (!port || !out) return NO;
    memset(out, 0, sizeof(*out));
    const char *pname = getprogname();
    if (pname && strncmp(pname, "com.apple.WebKit.GPU", 20u) == 0) {
        return NO;
    }
    CFTypeRef prop = IORegistryEntrySearchCFProperty(
        (io_registry_entry_t)port, kIOServicePlane, CFSTR(RDNA4DC_MEMORY_CAPS_PROPERTY),
        kCFAllocatorDefault, kIORegistryIterateParents);
    if (!prop) return NO;
    BOOL ok = NO;
    if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        NSDictionary *dict = (__bridge NSDictionary *)prop;
        out->version = [dict[@"version"] unsignedLongLongValue];
        out->physical = [dict[@"physical"] unsignedLongLongValue];
        out->pool = [dict[@"pool"] unsignedLongLongValue];
        out->visible = [dict[@"visible"] unsignedLongLongValue];
        out->application_budget = [dict[@"application_budget"] unsignedLongLongValue];
        out->max_buffer = [dict[@"max_buffer"] unsignedLongLongValue];
        out->composite_max_buffer = [dict[@"composite_max_buffer"] unsignedLongLongValue];
        ok = rdna4dc_native_memory_valid(out) ? YES : NO;
    }
    CFRelease(prop);
    return ok;
}

static void gm_msl_retain_lib(uintptr_t handle, void *ctx) {
    (void)ctx;
    if (handle) CFRetain((CFTypeRef)(void *)handle);
}

static void gm_msl_release_lib(uintptr_t handle, void *ctx) {
    (void)ctx;
    if (handle) CFRelease((CFTypeRef)(void *)handle);
}

static BOOL gm_build_msl_key(GarnetDevice *dev, NSString *source,
                             MTLCompileOptions *options, char outHex[65]) {
    NSData *srcUtf8 = [(source ?: @"") dataUsingEncoding:NSUTF8StringEncoding];
    garnet_msl_options_t mopts;
    memset(&mopts, 0, sizeof(mopts));
    if (options) {
        mopts.language_version = (uint64_t)options.languageVersion;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        mopts.fast_math_enabled = options.fastMathEnabled ? 1u : 0u;
#pragma clang diagnostic pop
        if ([options respondsToSelector:@selector(preserveInvariance)])
            mopts.preserve_invariance = options.preserveInvariance ? 1u : 0u;
        if ([options respondsToSelector:@selector(libraryType)])
            mopts.library_type = (uint32_t)options.libraryType;
        if ([options respondsToSelector:@selector(optimizationLevel)])
            mopts.optimization_level = (uint32_t)options.optimizationLevel;
        if ([options respondsToSelector:@selector(allowReferencingUndefinedSymbols)])
            mopts.allow_referencing_undefined_symbols = options.allowReferencingUndefinedSymbols ? 1u : 0u;
        if ([options respondsToSelector:@selector(enableLogging)])
            mopts.enable_logging = options.enableLogging ? 1u : 0u;
        if ([options respondsToSelector:@selector(maxTotalThreadsPerThreadgroup)])
            mopts.max_total_threads_per_threadgroup = (uint64_t)options.maxTotalThreadsPerThreadgroup;
        if ([options respondsToSelector:@selector(installName)] && options.installName.length)
            mopts.install_name = options.installName.UTF8String;
        if ([options respondsToSelector:@selector(mathMode)])
            mopts.math_mode = (uint32_t)((NSInteger (*)(id, SEL))objc_msgSend)(options, @selector(mathMode));
        if ([options respondsToSelector:@selector(mathFloatingPointFunctions)])
            mopts.math_floating_point_functions = (uint32_t)((NSInteger (*)(id, SEL))objc_msgSend)(options, @selector(mathFloatingPointFunctions));
    }
    mopts.os_version = RDNA4R.osVersion[0] ? RDNA4R.osVersion : "unknown";
    mopts.arch_tag = "x86_64";
    mopts.device_tag = dev->_mslDeviceTag[0] ? dev->_mslDeviceTag : "garnet";

    NSDictionary *macroDict = options.preprocessorMacros;
    NSUInteger nmac = macroDict.count;
    garnet_msl_macro_t *macros = nmac ? (garnet_msl_macro_t *)calloc(nmac, sizeof(*macros)) : NULL;
    NSMutableArray<NSString *> *strKeep = nmac ? [NSMutableArray arrayWithCapacity:nmac * 2u] : nil;
    size_t mi = 0u;
    if (macros) {
        for (id k in macroDict) {
            id v = macroDict[k];
            NSString *ks = [k description] ?: @"";
            NSString *vs = [v description] ?: @"";
            [strKeep addObject:ks];
            [strKeep addObject:vs];
            macros[mi].key = ks.UTF8String;
            macros[mi].value = vs.UTF8String;
            mi++;
        }
    }
    int ok = garnet_msl_compute_key((const char *)srcUtf8.bytes, srcUtf8.length,
                                    &mopts, macros, mi, outHex);
    free(macros);
    return ok ? YES : NO;
}

static MTLRenderPipelineReflection *gm_build_render_reflection(id dev,
                                                               MTLRenderPipelineDescriptor *d,
                                                               NSUInteger options,
                                                               NSError **err) {
    if (!(options & 3u)) return nil;
    NSData *vData = d.vertexFunction ? rdna4_function_reflection_data(d.vertexFunction) : nil;
    NSData *fData = d.fragmentFunction ? rdna4_function_reflection_data(d.fragmentFunction) : nil;
    Class cls = NSClassFromString(@"MTLRenderPipelineReflectionInternal");
    SEL initSel = sel_registerName("initWithVertexData:fragmentData:serializedVertexDescriptor:device:options:flags:");
    const BOOL isGlir = (rdna4_fn_is_glir(d.vertexFunction) ||
                         (d.fragmentFunction && rdna4_fn_is_glir(d.fragmentFunction))) ? YES : NO;
    MTLRenderPipelineReflection *reflection = nil;
    if (cls && vData.length && (!d.fragmentFunction || fData.length) &&
        [cls instancesRespondToSelector:initSel] && !isGlir) {
        @try {
            id vdescSer = (d.vertexDescriptor && [d.vertexDescriptor respondsToSelector:@selector(newSerializedDescriptor)])
                ? ((id (*)(id, SEL))objc_msgSend)(d.vertexDescriptor, @selector(newSerializedDescriptor)) : nil;
            GMReflectionFlags flags = { 0 };
            id refl = ((id (*)(id, SEL, NSData *, NSData *, id, id, NSUInteger, GMReflectionFlags))objc_msgSend)(
                [cls alloc], initSel, vData, fData, vdescSer, dev, options, flags);
            if (refl) reflection = (MTLRenderPipelineReflection *)refl;
        } @catch (NSException *ex) {
            (void)ex;
        }
    } else if (isGlir) {
        reflection = rdna4_glir_render_reflection(d.vertexFunction, d.fragmentFunction, err);
    }
    if (!reflection) {
        if (err && !*err) *err = rdna4_err(102, @"Render function reflection is unavailable");
        return nil;
    }
    if (!rdna4_argument_reflection(d.vertexFunction, rdna4nc_stage_arguments(reflection, RDNA4NC_VERTEX)) ||
        (d.fragmentFunction && !rdna4_argument_reflection(d.fragmentFunction, rdna4nc_stage_arguments(reflection, RDNA4NC_FRAGMENT)))) {
        if (err) *err = rdna4_err(102, @"Render argument pointer reflection does not match its encoded layout");
        return nil;
    }
    return reflection;
}

static MTLComputePipelineReflection *gm_build_compute_reflection(id dev,
                                                                 id<MTLFunction> fn,
                                                                 MTLStageInputOutputDescriptor *stageIn,
                                                                 BOOL openCLMode,
                                                                 NSUInteger options,
                                                                 NSError **err) {
    if (!fn || !(options & 3u)) return nil;
    NSData *cData = openCLMode ? nil : rdna4_function_reflection_data(fn);
    Class cls = NSClassFromString(@"MTLComputePipelineReflectionInternal");
    SEL initSel = sel_registerName("initWithSerializedData:serializedStageInputDescriptor:device:options:flags:");
    const BOOL isGlir = rdna4_fn_is_glir(fn);
    MTLComputePipelineReflection *reflection = nil;
    if (cls && cData.length && [cls instancesRespondToSelector:initSel] && !isGlir && !openCLMode) {
        @try {
            id serStage = (stageIn && [stageIn respondsToSelector:@selector(newSerializedDescriptor)])
                ? ((id (*)(id, SEL))objc_msgSend)(stageIn, @selector(newSerializedDescriptor)) : nil;
            GMReflectionFlags flags = { 0 };
            id refl = ((id (*)(id, SEL, NSData *, id, id, NSUInteger, GMReflectionFlags))objc_msgSend)(
                [cls alloc], initSel, cData, serStage, dev, options, flags);
            if (refl) reflection = (MTLComputePipelineReflection *)refl;
        } @catch (NSException *ex) {
            (void)ex;
        }
    } else if (openCLMode || isGlir || !cData.length) {
        reflection = rdna4_glir_compute_reflection_ex(fn, openCLMode, err);
    }
    if (!reflection) {
        if (err && !*err) *err = rdna4_err(101, @"Compute function reflection is unavailable");
        return nil;
    }
    if (!rdna4_argument_reflection(fn, rdna4nc_stage_arguments(reflection, RDNA4NC_COMPUTE))) {
        if (err) *err = rdna4_err(101, @"Compute argument pointer reflection does not match its encoded layout");
        return nil;
    }
    return reflection;
}

GARNET_INTERNAL_EXTERN RDNA4ComputePipelineState *rdna4_compute_pso_cache_get_keyed_ex(
    id dev, id fn, NSString *label, NSUInteger maxThreads, BOOL openCLMode);
GARNET_INTERNAL_EXTERN void rdna4_compute_pso_cache_put_keyed_ex(
    id dev, id fn, NSString *label, NSUInteger maxThreads, BOOL openCLMode, RDNA4ComputePipelineState *pso);

static BOOL rdna4_linked_functions_empty(MTLLinkedFunctions *lf) {
    if (!lf) return YES;
    if (lf.functions.count > 0u) return NO;
    if ([lf respondsToSelector:@selector(binaryFunctions)] && lf.binaryFunctions.count > 0u) return NO;
    if ([lf respondsToSelector:@selector(privateFunctions)] && lf.privateFunctions.count > 0u) return NO;
    if ([lf respondsToSelector:@selector(groups)] && lf.groups.count > 0u) return NO;
    return YES;
}

/* ---- GarnetDevice Production ObjC ABI Shell ---- */
/* Non-nil MTLArchitecture fallback so clients such as MLX reading
 * device.architecture.name.UTF8String never dereference nil. */
@interface RDNA4Architecture : NSObject <NSCopying> {
    NSString *_archName;
}
- (instancetype)initWithArchName:(NSString *)archName;
- (NSString *)name;
@end

@implementation RDNA4Architecture
- (instancetype)initWithArchName:(NSString *)archName {
    self = [super init];
    if (self) _archName = (archName.length ? [archName copy] : @"amdgpu_gfx12");
    return self;
}
- (NSString *)name { return _archName ?: @"amdgpu_gfx12"; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

@implementation GarnetDevice

+ (void)load {
    const char *n[] = { "MTLDevice", "MTLDeviceSPI" };
    rdna4_add_protocols(self, n, 2u, "GarnetDevice");
}

+ (void)initialize {
    if (self == GarnetDevice.class) garnet_metalfx_install();
}

+ (instancetype)sharedGarnetDevice {
    static GarnetDevice *g_dev = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (rdna4_allow()) g_dev = [[self alloc] init];
    });
    return g_dev;
}

- (void)gmInitCommonStateWithPort:(uint32_t)port {
    _gmAccelPort = port;
    if (!_lazyMuInited) {
        atomic_init(&_superLazyInited, false);
        atomic_init(&_lazyDone, false);
        pthread_mutexattr_t attr;
        pthread_mutexattr_init(&attr);
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        if (pthread_mutex_init(&_lazyMu, &attr) == 0) {
            _lazyMuInited = YES;
        }
        pthread_mutexattr_destroy(&attr);
    }
    _ws = rdna4_is_ws();
    if (port) {
        (void)IORegistryEntryGetRegistryEntryID((io_registry_entry_t)port, &_regId);
        _name = gm_query_ioreg_model_name(port);
        _nativeMemoryValid = gm_query_ioreg_native_memory(port, &_nativeMemory);
    }
    rdna4_argument_limit_prepare(_nativeMemoryValid ? &_nativeMemory : NULL);
#if !RDNA4_LAZY
    _gpuReady = rdna4_radv_open(NULL);
#endif
    _caps = _nativeMemoryValid
        ? rdna4dc_from_native_memory(&_nativeMemory, _ws ? 1 : 0)
        : rdna4_device_caps();
    if (!_name.length) {
        _name = [NSString stringWithUTF8String:_caps.name];
    }

    if (!_mslMuInited) {
        if (pthread_mutex_init(&_mslMu, NULL) == 0) {
            _mslMuInited = YES;
        }
    }
    if (!_mslCacheInited) {
        garnet_msl_cache_init(&_mslCache, GARNET_MSL_MEM_CAP_DEFAULT,
                              gm_msl_retain_lib, gm_msl_release_lib, NULL);
        _mslCacheInited = YES;
    }

    uint32_t vid = RDNA4R.ok ? RDNA4R.coreDev.props.vendorID : 0x1002u;
    uint32_t did = RDNA4R.ok ? RDNA4R.coreDev.props.deviceID : 0u;
    uint32_t rev = RDNA4R.ok ? (RDNA4R.coreDev.props.driverVersion & 0xffu) : 0u;
    (void)gm_msl_cache_device_tag(vid, did, rev, RDNA4R.osVersion,
                                  _mslDeviceTag, sizeof(_mslDeviceTag));
    if (RDNA4R.cachePlan.msl_dir[0]) {
        snprintf(_mslCacheDir, sizeof(_mslCacheDir), "%s/%s",
                 RDNA4R.cachePlan.msl_dir, _mslDeviceTag);
    }

    if (_ws) {
        (void)rdna4_ca_sw_compat();
        uint32_t compatPort = port;
        if (!compatPort && [self respondsToSelector:@selector(acceleratorPort)]) {
            compatPort = ((uint32_t (*)(id, SEL))objc_msgSend)(self, @selector(acceleratorPort));
        }
        if (compatPort) rdna4_coredisplay_compat((io_service_t)compatPort);
    } else {
        rdna4_attach_video_bridge();
    }
    if (!_pretranslateRetained) {
        rdna4_pretranslate_retain_device();
        _pretranslateRetained = YES;
    }
}

- (instancetype)initWithAcceleratorPort:(uint32_t)port {
    /* Must call super initWithAcceleratorPort: BEFORE declining so ARC teardown
     * in -[_MTLDevice dealloc] never calls dispatch_release(NULL) on an uninit object. */
    self = [super initWithAcceleratorPort:port];
    if (!self) return nil;
    if (!rdna4_allow()) return nil;
    if (!rdna4_kext_compatible_for_port(port)) return nil;
    [self gmInitCommonStateWithPort:port];
    if (self && !rdna4_is_ws()) rdna4_gl_surfaces_install();
    return self;
}

- (instancetype)init {
    self = [super init];
    if (!self) return nil;
    if (!rdna4_allow()) return nil;
    if (!rdna4_kext_compatible_for_port(0u)) return nil;
    [self gmInitCommonStateWithPort:0u];
    if (self && !rdna4_is_ws()) rdna4_gl_surfaces_install();
    return self;
}

- (void)dealloc {
    if (_pretranslateRetained) {
        rdna4_pretranslate_release_device();
        _pretranslateRetained = NO;
    }
    if (_mslCacheInited) {
        garnet_msl_cache_destroy(&_mslCache);
        _mslCacheInited = NO;
    }
    if (_mslMuInited) {
        pthread_mutex_destroy(&_mslMu);
        _mslMuInited = NO;
    }
    if (_lazyMuInited) {
        pthread_mutex_destroy(&_lazyMu);
        _lazyMuInited = NO;
    }
}

static BOOL gm_device_mock_or_test_mode(void) {
    const char *m = garnet_getenv("RADV_DARWIN_MOCK");
    if (m && strcmp(m, "0") != 0) return YES;
    const char *t = garnet_getenv("RDNA4M_TEST_INPROC");
    if (t && strcmp(t, "0") != 0) return YES;
    const char *r = garnet_getenv("RDNA4M_TEST_READY");
    if (r && strcmp(r, "0") != 0) return YES;
    return NO;
}

- (uint32_t)gmSuperAcceleratorPort {
    if ([MTLIOAccelDevice instancesRespondToSelector:@selector(acceleratorPort)]) {
        struct objc_super sup = { self, [MTLIOAccelDevice class] };
        return ((uint32_t (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(acceleratorPort));
    }
    return 0u;
}

- (uint32_t)gmEffectiveAcceleratorPort {
    uint32_t p = [self gmSuperAcceleratorPort];
    return p ? p : _gmAccelPort;
}

- (void)lazyInitialize {
    if (atomic_load_explicit(&_lazyDone, memory_order_acquire)) return;
    if (_lazyMuInited) pthread_mutex_lock(&_lazyMu);
    if (!atomic_load_explicit(&_lazyDone, memory_order_acquire)) {
        /* Invoke -[MTLIOAccelDevice lazyInitialize] once on live accelerator-backed devices so
         * _sharedRef (IOAccelSharedCreate + dirty ring) initializes natively alongside RADV,
         * while staying strictly skipped when acceleratorPort == 0 or under mock/unit tests.
         * Publish _superLazyInited ONLY AFTER [super lazyInitialize] completes so concurrent
         * callers serialize behind _lazyMu and never observe sharedRef == NULL. */
        if (!atomic_load_explicit(&_superLazyInited, memory_order_acquire) &&
            !_superLazyRunning &&
            !gm_device_mock_or_test_mode() && [self gmSuperAcceleratorPort] != 0u &&
            [MTLIOAccelDevice instancesRespondToSelector:@selector(lazyInitialize)]) {
            _superLazyRunning = YES;
            [super lazyInitialize];
            _superLazyRunning = NO;
            atomic_store_explicit(&_superLazyInited, true, memory_order_release);
        }
        if (!_gpuReady) {
            _gpuReady = rdna4_radv_open(NULL);
            if (_gpuReady) {
                _caps = rdna4_device_caps();
                uint32_t vid = RDNA4R.coreDev.props.vendorID;
                uint32_t did = RDNA4R.coreDev.props.deviceID;
                uint32_t rev = RDNA4R.coreDev.props.driverVersion & 0xffu;
                (void)gm_msl_cache_device_tag(vid, did, rev, RDNA4R.osVersion,
                                              _mslDeviceTag, sizeof(_mslDeviceTag));
                if (RDNA4R.cachePlan.msl_dir[0]) {
                    snprintf(_mslCacheDir, sizeof(_mslCacheDir), "%s/%s",
                             RDNA4R.cachePlan.msl_dir, _mslDeviceTag);
                }
            }
        }
        if (_gpuReady && !_superLazyRunning) {
            atomic_store_explicit(&_lazyDone, true, memory_order_release);
        }
    }
    if (_lazyMuInited) pthread_mutex_unlock(&_lazyMu);
}

- (BOOL)supportLazyInitialization { return RDNA4_LAZY ? YES : NO; }
- (void)_purgeDevice { RDNA4LOG("_purgeDevice: no-op on Vulkan backend"); }

- (id)compiler {
    id native = [super compiler];
    if (native) return native;
    static RDNA4ReflectionCompiler *fallbackCompiler = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ fallbackCompiler = [RDNA4ReflectionCompiler new]; });
    return fallbackCompiler;
}

- (id)targetDeviceArchitecture {
    static id archObj = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class cls = objc_getClass("MTLTargetDeviceArchitecture");
        if (!cls) return;
        id a = [[cls alloc] init];
        if ([a respondsToSelector:@selector(setCpuType:)])
            ((void (*)(id, SEL, uint32_t))objc_msgSend)(a, @selector(setCpuType:), GM_TARGET_ARCH_CPUTYPE);
        if ([a respondsToSelector:@selector(setSubType:)])
            ((void (*)(id, SEL, uint32_t))objc_msgSend)(a, @selector(setSubType:), GM_TARGET_ARCH_SUBTYPE);
        if ([a respondsToSelector:@selector(setVersion:)])
            ((void (*)(id, SEL, GMTargetArchVersion))objc_msgSend)(a, @selector(setVersion:), (GMTargetArchVersion){ 1u, 0u, 0u });
        if ([a respondsToSelector:@selector(setDriverVersion:)])
            ((void (*)(id, SEL, uint64_t))objc_msgSend)(a, @selector(setDriverVersion:), 1ull);
        archObj = a;
    });
    return archObj;
}

- (id)architecture {
    Class sc = [MTLIOAccelDevice class];
    if ([sc instancesRespondToSelector:@selector(architecture)]) {
        struct objc_super sup = { self, sc };
        id native = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(architecture));
        if (native && [native respondsToSelector:@selector(name)]) {
            id nm = ((id (*)(id, SEL))objc_msgSend)(native, @selector(name));
            if ([nm isKindOfClass:NSString.class] &&
                [(NSString *)nm length] > 0u &&
                [(NSString *)nm caseInsensitiveCompare:@"Unknown"] != NSOrderedSame) {
                return native;
            }
        }
    }
    static id fallbackArch = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *archName = @"amdgpu_gfx12";
        Class cls = objc_getClass("MTLArchitecture");
        SEL initName = sel_registerName("initWithName:");
        if (cls && [cls instancesRespondToSelector:initName]) {
            id built = ((id (*)(id, SEL, id))objc_msgSend)([cls alloc], initName, archName);
            if (built && [built respondsToSelector:@selector(name)]) {
                id nm = ((id (*)(id, SEL))objc_msgSend)(built, @selector(name));
                if ([nm isKindOfClass:NSString.class] && [(NSString *)nm length] > 0u) {
                    fallbackArch = built;
                }
            }
        }
        if (!fallbackArch) {
            fallbackArch = [[RDNA4Architecture alloc] initWithArchName:archName];
        }
    });
    return fallbackArch;
}

/* ---- Device Identity & Capabilities ---- */
- (id)originalObject { return self; }
- (NSString *)name { return _name ?: @"AMD Radeon (Garnet)"; }
- (NSString *)vendorName { return @"AMD"; }
- (NSString *)productName { return [self name]; }
- (NSString *)familyName { return @""; }
- (uint64_t)registryID { return _regId; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isRemovable { return NO; }
- (BOOL)isHeadless { return rdna4_headless([self gmEffectiveAcceleratorPort]); }
- (BOOL)hasUnifiedMemory { return NO; }
- (MTLDeviceLocation)location { return MTLDeviceLocationSlot; }

- (NSUInteger)locationNumber {
    const uint32_t port = [self gmEffectiveAcceleratorPort];
    if (!port) return 0u;
    CFTypeRef prop = IORegistryEntrySearchCFProperty(
        (io_registry_entry_t)port, kIOServicePlane, CFSTR("pcidebug"),
        kCFAllocatorDefault, kIORegistryIterateParents);
    if (!prop) return 0u;
    uint32_t slot = 0u;
    char buf[128] = { 0 };
    if (CFGetTypeID(prop) == CFStringGetTypeID() &&
        CFStringGetCString((CFStringRef)prop, buf, sizeof(buf), kCFStringEncodingUTF8)) {
        slot = rdna4sp_pci_location_number(buf);
    }
    CFRelease(prop);
    return (NSUInteger)slot;
}

- (uint64_t)maxTransferRate {
    const uint32_t port = [self gmEffectiveAcceleratorPort];
    if (port) {
        CFTypeRef prop = IORegistryEntrySearchCFProperty(
            (io_registry_entry_t)port, kIOServicePlane, CFSTR("IOPCIExpressLinkCapabilities"),
            kCFAllocatorDefault, kIORegistryIterateParents);
        uint64_t caps = 0ull, rate = 0ull;
        if (prop) {
            if (rdna4_number_u64(prop, &caps)) rate = rdna4sp_pcie_rate(caps);
            CFRelease(prop);
            if (rate) return rate;
        }
    }
    return 32000ull;
}

- (NSUInteger)featureProfile { return 10000u; }
- (int)llvmVersion {
    Class sc = [MTLIOAccelDevice class];
    if ([sc instancesRespondToSelector:@selector(llvmVersion)]) {
        struct objc_super sup = { self, sc };
        int v = ((int (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(llvmVersion));
        if (v >= (int)GARNET_GLIR_MIN_LLVM_VER && v <= (int)GARNET_GLIR_MAX_LLVM_VER) return v;
    }
    return (int)GARNET_GLIR_DEFAULT_LLVM_VER;
}
- (uint64_t)singleFPConfig { return 0x3Full; }
- (uint64_t)doubleFPConfig { return 0x3Full; }
- (BOOL)supportsUnalignedVertexFetch { return YES; }
- (uint64_t)recommendedMaxWorkingSetSize { return [self rdna4MemoryCaps].working_set; }
- (uint64_t)dedicatedMemorySize {
    rdna4dc_caps caps = [self rdna4MemoryCaps];
    return rdna4dc_dedicated_memory_size(_nativeMemoryValid ? &_nativeMemory : NULL, &caps);
}
- (NSUInteger)maxBufferLength { return (NSUInteger)[self rdna4MemoryCaps].buffer_length; }
- (NSUInteger)currentAllocatedSize {
    return (NSUInteger)atomic_load_explicit(&rdna4_alloc_total, memory_order_acquire);
}
- (MTLSize)maxThreadsPerThreadgroup {
    rdna4dc_caps caps = [self rdna4MemoryCaps];
    return MTLSizeMake(caps.workgroup_size[0], caps.workgroup_size[1], caps.workgroup_size[2]);
}
- (NSUInteger)maxThreadgroupMemoryLength { return [self rdna4MemoryCaps].shared_memory; }
- (NSUInteger)minConstantBufferAlignmentBytes {
    NSUInteger alignment = 4u;
    if (RDNA4R.ok) {
        if (RDNA4R.lim.minUniformBufferOffsetAlignment > alignment)
            alignment = (NSUInteger)RDNA4R.lim.minUniformBufferOffsetAlignment;
        if (RDNA4R.lim.minStorageBufferOffsetAlignment > alignment)
            alignment = (NSUInteger)RDNA4R.lim.minStorageBufferOffsetAlignment;
    }
    return alignment;
}
/* Match _MTLDevice Mac2 limits (16B): kernel compute_linear_layout aligns VRAM pitch to 256B,
 * while Apple's _mtlValidateStrideTextureParameters aborts if IOSurface bytesPerRow fails this. */
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 16u; }
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 16u; }
- (NSUInteger)maxArgumentBufferSamplerCount {
    uint32_t limit = 0u;
    if (!rdna4_is_ws() &&
        rdna4_argument_limit_snapshot_public_limit(&RDNA4ALS, &limit) == RDNA4_ARGUMENT_LIMIT_RESULT_OK) {
        return (NSUInteger)limit;
    }
    RDNA4_ONCE("maxArgumentBufferSamplerCount: immutable source unavailable; preserving superclass Tier1 value");
    Class sc = [MTLIOAccelDevice class];
    if ([sc instancesRespondToSelector:_cmd]) {
        struct objc_super sup = { self, sc };
        return ((NSUInteger (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
    }
    return 16u;
}
- (MTLArgumentBuffersTier)argumentBuffersSupport {
    if (rdna4_is_ws()) {
        Class sc = [MTLIOAccelDevice class];
        if ([sc instancesRespondToSelector:@selector(argumentBuffersSupport)]) {
            struct objc_super sup = { self, sc };
            return ((MTLArgumentBuffersTier (*)(struct objc_super *, SEL))objc_msgSendSuper)(
                &sup, @selector(argumentBuffersSupport));
        }
        return MTLArgumentBuffersTier1;
    }
    return MTLArgumentBuffersTier2;
}
- (BOOL)areRasterOrderGroupsSupported { return RDNA4R.ok ? RDNA4R.fragInterlock : YES; }
- (BOOL)areBarycentricCoordsSupported { return YES; }
- (BOOL)supportsShaderBarycentricCoordinates { return YES; }
- (BOOL)supportsPullModelInterpolation { return YES; }
- (BOOL)supportsFunctionPointers { return rdna4_dynlib_vft_translator_ready(); }
- (BOOL)supportsFunctionPointersFromRender { return rdna4_dynlib_vft_translator_ready(); }
- (BOOL)supportsDynamicLibraries { return rdna4_dynlib_vft_translator_ready(); }
- (BOOL)supportsRenderDynamicLibraries { return rdna4_dynlib_vft_translator_ready(); }
- (BOOL)supportsBinaryArchives { return rdna4x_active(); }
- (BOOL)supportsRaytracing { return rdna4_rt_runtime_supports_raytracing(); }
- (BOOL)supportsRaytracingFromRender { return rdna4_rt_runtime_supports_raytracing_from_render(); }
- (BOOL)supportsPrimitiveMotionBlur { return rdna4_rt_runtime_supports_primitive_motion_blur(); }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return YES; }
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsBCTextureCompression { return YES; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)supportsTimestampQueries { return RDNA4R.ok ? (RDNA4R.timestampValidBits > 0u) : YES; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }
- (BOOL)areProgrammableSamplePositionsSupported { return RDNA4R.ok ? RDNA4R.sampleLocationsExt : YES; }

- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count {
    if (!positions || !count) return;
    static const MTLSamplePosition kPos1[1] = { { 0.5f, 0.5f } };
    static const MTLSamplePosition kPos2[2] = { { 0.75f, 0.75f }, { 0.25f, 0.25f } };
    static const MTLSamplePosition kPos4[4] = {
        { 0.375f, 0.125f }, { 0.875f, 0.375f }, { 0.125f, 0.625f }, { 0.625f, 0.875f },
    };
    static const MTLSamplePosition kPos8[8] = {
        { 0.5625f, 0.3125f }, { 0.4375f, 0.6875f }, { 0.8125f, 0.5625f }, { 0.3125f, 0.1875f },
        { 0.1875f, 0.8125f }, { 0.0625f, 0.4375f }, { 0.6875f, 0.9375f }, { 0.9375f, 0.0625f },
    };
    const MTLSamplePosition *src = (count == 1u) ? kPos1 : (count == 2u) ? kPos2 : (count == 4u) ? kPos4 : kPos8;
    NSUInteger n = (count == 1u || count == 2u || count == 4u || count == 8u) ? count : 1u;
    for (NSUInteger i = 0u; i < n; ++i) positions[i] = src[i];
}

- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily {
    gm_proc_class_t pc = _ws ? GM_PROC_WS : GM_PROC_OTHER;
    if (!gm_gate_supports_family(pc, (uint32_t)gpuFamily, garnet_getenv("GARNET_METAL4")))
        return NO;
    if ((uint32_t)gpuFamily == 5002u) {
        return rdna4_mtl4_commands_available(NULL);
    }
    return YES;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet {
    /* Legacy macOS feature sets: macOS_GPUFamily1_v1 (10000) .. macOS_GPUFamily2_v1 (10005),
     * including macOS_ReadWriteTextureTier2 (10002). */
    const unsigned long fs = (unsigned long)featureSet;
    if (fs < 10000ul || fs > 10005ul) return NO;
    return [self supportsFamily:MTLGPUFamilyMac2];
}

- (BOOL)deviceSupportsFeatureSet:(MTLFeatureSet)featureSet {
    return [self supportsFeatureSet:featureSet];
}
#pragma clang diagnostic pop

- (BOOL)supportsTextureSampleCount:(NSUInteger)sampleCount {
    return sampleCount == 1 || sampleCount == 2 || sampleCount == 4 || sampleCount == 8;
}

- (BOOL)supportsSampleCount:(NSUInteger)sampleCount {
    return [self supportsTextureSampleCount:sampleCount];
}

- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count {
    return count == 1u;
}

- (BOOL)supportsCustomBorderColor {
    return RDNA4R.customBorderColors && RDNA4R.customBorderColorWithoutFormat;
}

- (BOOL)isCustomBorderColorSupported {
    return [self supportsCustomBorderColor];
}

- (BOOL)supportsBlackOrWhiteSamplerBorderColors {
    return YES;
}

- (BOOL)supportsForceSeamsOnCubemaps {
    return YES;
}

- (BOOL)supports32bpcMSAATextures {
    return YES;
}

- (BOOL)supportsOpenCLTextureWriteSwizzles {
    return YES;
}

- (BOOL)supportsPrimitiveRestartOverride {
    return YES;
}

- (BOOL)supportsSharedStorageHeapResources {
    return YES;
}

- (float)maxPointSize {
    return RDNA4R.lim.pointSizeRange[1] > 1.0f ? RDNA4R.lim.pointSizeRange[1] : 2048.0f;
}

- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format {
    (void)format;
    return 256;
}

- (NSUInteger)minLinearTexturePitchAlignmentForDescriptor:(MTLTextureDescriptor *)desc
                                         mustMatchExactly:(NSUInteger *)mustMatchExactly {
    if (mustMatchExactly) *mustMatchExactly = 0u;
    const MTLPixelFormat pf = desc ? desc.pixelFormat : MTLPixelFormatRGBA8Unorm;
    const NSUInteger baseAlign = [self minimumLinearTextureAlignmentForPixelFormat:pf];
    return (NSUInteger)gm_min_linear_texture_pitch_alignment(
        (uint32_t)pf, (uint64_t)baseAlign, false);
}

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format {
    (void)format;
    return 256;
}

- (NSArray<id<MTLCounterSet>> *)counterSets {
    return rdna4_device_counter_sets();
}

- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint {
    return rdna4_device_supports_counter_sampling(samplingPoint);
}

- (id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:(MTLCounterSampleBufferDescriptor *)descriptor
                                                             error:(NSError **)error {
    if (error) *error = nil;
    return rdna4_device_new_counter_sample_buffer(self, descriptor, error);
}

- (void)sampleTimestamps:(MTLTimestamp *)cpuTimestamp gpuTimestamp:(MTLTimestamp *)gpuTimestamp {
    rdna4_device_sample_timestamps(cpuTimestamp, gpuTimestamp);
}

- (id)newGLDrawable {
    if (!rdna4_is_ws()) rdna4_gl_surfaces_install();
    return [GarnetGLDrawable new];
}

- (int)getSurfaceMode:(unsigned long long *)mode width:(unsigned *)width
               height:(unsigned *)height forId:(uint32_t)sid {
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

/* ---- Command Queues ---- */
- (id<MTLCommandQueue>)newCommandQueue {
    [self lazyInitialize];
    rdna4_radv_open(NULL);
    return (id<MTLCommandQueue>)[[RDNA4CommandQueue alloc] initWithDevice:(id<MTLDevice>)self];
}

- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCount {
    (void)maxCount;
    return [self newCommandQueue];
}

- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)descriptor {
    [self lazyInitialize];
    rdna4_radv_open(NULL);
    return (id<MTLCommandQueue>)[[RDNA4CommandQueue alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor];
}

/* ---- Buffers & Textures ---- */
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)len options:(MTLResourceOptions)opts {
    opts &= ~RDNA4_OPT_INTERNAL_MASK;
    const NSUInteger sm = (opts >> 4) & 0xFu;
    if (len == 0u || sm > 2u) return nil;
    [self lazyInitialize];
    rdna4_radv_open(NULL);
    return (id<MTLBuffer>)[[RDNA4Buffer alloc] initWithDevice:self length:len options:opts
                                                        bytes:NULL noCopy:NO readOnly:NO heap:nil];
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)ptr length:(NSUInteger)len options:(MTLResourceOptions)opts {
    opts &= ~RDNA4_OPT_INTERNAL_MASK;
    const NSUInteger sm = (opts >> 4) & 0xFu;
    if (len == 0u || sm == MTLStorageModePrivate || sm > 2u) return nil;
    [self lazyInitialize];
    rdna4_radv_open(NULL);
    return (id<MTLBuffer>)[[RDNA4Buffer alloc] initWithDevice:self length:len options:opts
                                                        bytes:ptr noCopy:NO readOnly:NO heap:nil];
}

- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)ptr length:(NSUInteger)len
                                  options:(MTLResourceOptions)opts
                              deallocator:(void (^)(void *pointer, NSUInteger length))deallocator {
    opts &= ~RDNA4_OPT_INTERNAL_MASK;
    const NSUInteger sm = (opts >> 4) & 0xFu;
    if (!ptr || len == 0u || sm == MTLStorageModePrivate || sm > 2u) return nil;
    [self lazyInitialize];
    rdna4_radv_open(NULL);
    return (id<MTLBuffer>)[[RDNA4Buffer alloc] initWithDevice:self bytesNoCopy:ptr length:len
                                                      options:opts deallocator:deallocator error:NULL];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    [self lazyInitialize];
    rdna4_radv_open(NULL);
    return (id<MTLTexture>)[[RDNA4Texture alloc] initWithDevice:self descriptor:desc heap:nil error:NULL];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane {
    [self lazyInitialize];
    rdna4_radv_open(NULL);
    return (id<MTLTexture>)[[RDNA4Texture alloc] initWithDevice:self descriptor:desc
                                                      iosurface:iosurface plane:plane];
}

- (id<MTLTexture>)newTextureWithSurface:(id)surface buffer:(NSUInteger)buffer {
    if (!surface) return nil;
    [self lazyInitialize];
    rdna4_radv_open(NULL);
    return (id<MTLTexture>)[[RDNA4Texture alloc] initIOAccelSurfaceBufferWithDevice:self
                                                                            surface:surface
                                                                             buffer:buffer];
}

/* Called by -[_MTLDevice newSharedTextureWithDescriptor:] to build the IOSurfaceCreate
 * properties dictionary (+1 retained NSMutableDictionary under ARC copy-family rules).
 * _MTLDevice appends its kMetal* metadata (including kMetalRegistryID) before IOSurfaceCreate,
 * enabling -[MTLIOAccelTexture newSharedTextureHandle] and -[MTLDevice newSharedTextureWithHandle:]. */
- (NSMutableDictionary *)copyIOSurfaceSharedTextureProperties:(MTLTextureDescriptor *)desc {
    if (!desc) return nil;
    if (desc.width > UINT32_MAX || desc.height > UINT32_MAX || desc.depth > UINT32_MAX ||
        desc.mipmapLevelCount > UINT32_MAX || desc.arrayLength > UINT32_MAX ||
        desc.sampleCount > UINT32_MAX) {
        return nil;
    }
    if ([desc respondsToSelector:@selector(swizzle)]) {
        MTLTextureSwizzleChannels swz = desc.swizzle;
        if (!gm_tex_swizzle_valid((uint8_t)swz.red, (uint8_t)swz.green,
                                  (uint8_t)swz.blue, (uint8_t)swz.alpha)) {
            return nil;
        }
    }
    const RDNA4Fmt *fmt = rdna4_fmt(desc.pixelFormat);
    if (!fmt) return nil;
    const NSUInteger linearAlign = [self minimumLinearTextureAlignmentForPixelFormat:desc.pixelFormat];
    const uint32_t max2D = (RDNA4R.ok && RDNA4R.lim.maxImageDimension2D > 0u &&
                            RDNA4R.lim.maxImageDimension2D < 16384u)
        ? RDNA4R.lim.maxImageDimension2D
        : 16384u;
    gm_shared_tex_iosurface_props_t lay;
    if (!gm_shared_tex_iosurface_layout((uint32_t)desc.textureType,
                                        (uint32_t)desc.pixelFormat,
                                        (uint32_t)desc.width,
                                        (uint32_t)desc.height,
                                        (uint32_t)desc.depth,
                                        (uint32_t)desc.mipmapLevelCount,
                                        (uint32_t)desc.arrayLength,
                                        (uint32_t)desc.sampleCount,
                                        (uint32_t)fmt->bpp,
                                        (fmt->flags & RDNA4F_BC) != 0u,
                                        rdna4_fmt_ds(desc.pixelFormat) != NULL,
                                        (uint64_t)linearAlign,
                                        max2D,
                                        &lay)) {
        return nil;
    }
    NSMutableDictionary *props = [[NSMutableDictionary alloc] initWithCapacity:8u];
    if (!props) return nil;
    props[(__bridge NSString *)kIOSurfaceWidth]           = @(lay.width);
    props[(__bridge NSString *)kIOSurfaceHeight]          = @(lay.height);
    props[(__bridge NSString *)kIOSurfaceBytesPerElement] = @(lay.bytes_per_element);
    props[(__bridge NSString *)kIOSurfaceBytesPerRow]     = @(lay.bytes_per_row);
    props[(__bridge NSString *)kIOSurfaceAllocSize]       = @(lay.alloc_size);
    if (lay.iosurface_pixel_format != 0u) {
        props[(__bridge NSString *)kIOSurfacePixelFormat] = @(lay.iosurface_pixel_format);
    }
    return props;
}

static pthread_once_t g_noCopyTilePoolOnce = PTHREAD_ONCE_INIT;
static BOOL           g_noCopyTilePoolEnabled = YES;

static void gm_nocopy_tile_pool_env_init(void) {
    const char *e = garnet_getenv("GARNET_NO_NOCOPY_TILE_POOL");
    g_noCopyTilePoolEnabled = (e && strcmp(e, "1") == 0) ? NO : YES;
}

static BOOL gm_nocopy_tile_pool_enabled(void) {
    pthread_once(&g_noCopyTilePoolOnce, gm_nocopy_tile_pool_env_init);
    return g_noCopyTilePoolEnabled;
}

- (id<MTLTexture>)gmNewNoCopyTexture:(void *)ptr length:(NSUInteger)len
                         deallocator:(void (^)(void *, NSUInteger))dealloc
                          descriptor:(MTLTextureDescriptor *)desc
                              offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    if (!ptr || !len || !desc) return nil;
    /* When caller transfers ownership via a deallocator block for a small/medium read-only tile
     * (<= 2 MiB), copy into a pooled host-cached RDNA4Buffer instead of per-tile kernel host-BO
     * import / GEMVA / page-pin / TLB flush. Keep deallocator attached to the buffer so it fires
     * cleanly on release (and never if texture creation returns nil). When deallocator == nil,
     * caller retains ownership and may mutate ptr in-place, so stay on true NoCopy. */
    if (gm_nocopy_tile_pool_eligible(dealloc != nil, (uint32_t)desc.usage, (uint64_t)len,
                                     GM_NOCOPY_TILE_POOL_MAX_BYTES,
                                     !gm_nocopy_tile_pool_enabled())) {
        [self lazyInitialize];
        rdna4_radv_open(NULL);
        const size_t readable = gm_host_ptr_readable_extent(ptr, (size_t)len);
        const gm_nocopy_bounds_t bounds = gm_nocopy_bounds_plan((size_t)len, readable, false);
        RDNA4Buffer *pbuf = [[RDNA4Buffer alloc] initWithDevice:self
                                                         length:len
                                                        options:(MTLResourceStorageModeShared |
                                                                 RDNA4_OPT_HOST_CACHED |
                                                                 RDNA4_OPT_NOZERO)
                                                          bytes:NULL
                                                         noCopy:NO
                                                       readOnly:NO
                                                           heap:nil];
        if (pbuf) {
            if (pbuf->_ptr) {
                if (bounds.copy_bytes > 0u) {
                    if (pbuf->_mem.devLocal &&
                        gm_vk_mem_type_is_wc_bar0(&RDNA4R.coreDev.mem_props, pbuf->_mem.mt)) {
                        gm_wc_memcpy(pbuf->_ptr, ptr, bounds.copy_bytes);
                    } else {
                        memcpy(pbuf->_ptr, ptr, bounds.copy_bytes);
                    }
                }
                if (bounds.zero_tail_bytes > 0u)
                    memset((uint8_t *)pbuf->_ptr + bounds.copy_bytes, 0, bounds.zero_tail_bytes);
                if (pbuf->_mem.devLocal) gm_wc_sfence();
            }
            pbuf->_hostReadOnly = YES;
            pbuf->_origHostPtr = ptr;
            pbuf->_deallocator = [dealloc copy];
            id<MTLTexture> tex = [(id<MTLBuffer>)pbuf newTextureWithDescriptor:desc offset:offset bytesPerRow:bpr];
            if (!tex) {
                pbuf->_deallocator = nil;
                pbuf->_origHostPtr = NULL;
                return nil;
            }
            return tex;
        }
    }
    id<MTLBuffer> buf = [self newBufferWithBytesNoCopy:ptr length:len
                                               options:MTLResourceStorageModeShared
                                           deallocator:dealloc];
    if (!buf) return nil;
    return [buf newTextureWithDescriptor:desc offset:offset bytesPerRow:bpr];
}

- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)ptr length:(NSUInteger)len
                                 descriptor:(MTLTextureDescriptor *)desc
                                deallocator:(void (^)(void *, NSUInteger))deallocator {
    const RDNA4Fmt *f = desc ? rdna4_fmt(desc.pixelFormat) : NULL;
    NSUInteger bpr = (f && desc) ? (desc.width * (NSUInteger)f->bpp) : 0u;
    return [self gmNewNoCopyTexture:ptr length:len deallocator:deallocator
                         descriptor:desc offset:0u bytesPerRow:bpr];
}

- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)ptr length:(NSUInteger)len
                                      descriptor:(MTLTextureDescriptor *)desc
                                          offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    return [self gmNewNoCopyTexture:ptr length:len deallocator:nil
                         descriptor:desc offset:offset bytesPerRow:bpr];
}

- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)ptr length:(NSUInteger)len
                                     deallocator:(void (^)(void *, NSUInteger))deallocator
                                      descriptor:(MTLTextureDescriptor *)desc
                                          offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    return [self gmNewNoCopyTexture:ptr length:len deallocator:deallocator
                         descriptor:desc offset:offset bytesPerRow:bpr];
}

/* ---- Heaps, Sparse/PRT, & Size/Align Queries ---- */
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)desc {
    [self lazyInitialize];
    rdna4_radv_open(NULL);
    if (desc && (NSInteger)desc.type == RDNA4SP_HEAP_SPARSE) {
        return rdna4_sparse_heap_new(self, desc, NULL);
    }
    return (id<MTLHeap>)[[RDNA4Heap alloc] initWithDevice:self descriptor:desc];
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    (void)options;
    uint64_t sz = 0, al = 0;
    uint64_t gran = RDNA4R.ok ? RDNA4R.lim.bufferImageGranularity : 1ull;
    if (!rdna4ha_buffer_query_fast((uint64_t)length, 256ull, gran ? gran : 1ull, &sz, &al))
        return (MTLSizeAndAlign){ 0, 1 };
    return (MTLSizeAndAlign){ (NSUInteger)sz, (NSUInteger)al };
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d {
    rdna4_radv_open(NULL);
    if (!RDNA4R.ok) return (MTLSizeAndAlign){ 0, 1 };
    NSError *error = nil;
    RDNA4HeapImagePlan plan;
    if (!rdna4_heap_image_plan_make(d, YES, &plan, &error))
        return (MTLSizeAndAlign){ 0, 1 };
    VkImage image = VK_NULL_HANDLE;
    PFN_vkCreateImage vkCreateImage = RDNA4R.coreDev.vk.create_image;
    if (!vkCreateImage || vkCreateImage(RDNA4R.dev, &plan.create, NULL, &image) != VK_SUCCESS)
        return (MTLSizeAndAlign){ 0, 1 };
    VkMemoryRequirements mr;
    rdna4_requirements2(VK_NULL_HANDLE, image, &mr, NULL, NULL, YES);
    if (RDNA4R.coreDev.vk.destroy_image) RDNA4R.coreDev.vk.destroy_image(RDNA4R.dev, image, NULL);
    uint64_t sz = 0, al = 0;
    if (!rdna4ha_query_extent(mr.size, mr.alignment, RDNA4R.lim.bufferImageGranularity,
                              0, 1ull, &sz, &al))
        return (MTLSizeAndAlign){ 0, 1 };
    return (MTLSizeAndAlign){ (NSUInteger)sz, (NSUInteger)al };
}

- (NSUInteger)sparseTileSizeInBytes {
    return rdna4_device_sparse_tile_size_in_bytes();
}

- (NSUInteger)sparseTileSizeInBytesForSparsePageSize:(NSInteger)sparsePageSize {
    return rdna4_device_sparse_tile_size_for_page_size(sparsePageSize);
}

- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount {
    return rdna4_device_sparse_tile_size(textureType, pixelFormat, sampleCount);
}

- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount
                          sparsePageSize:(NSInteger)sparsePageSize {
    return rdna4_device_sparse_tile_size_with_page_size(textureType, pixelFormat, sampleCount, sparsePageSize);
}

- (void)convertSparsePixelRegions:(const MTLRegion *)pixelRegions
                    toTileRegions:(MTLRegion *)tileRegions
                     withTileSize:(MTLSize)tileSize
                    alignmentMode:(MTLSparseTextureRegionAlignmentMode)mode
                       numRegions:(NSUInteger)numRegions {
    rdna4_device_convert_sparse_pixel_regions(pixelRegions, tileRegions, tileSize, mode, numRegions);
}

- (void)convertSparseTileRegions:(const MTLRegion *)tileRegions
                  toPixelRegions:(MTLRegion *)pixelRegions
                    withTileSize:(MTLSize)tileSize
                      numRegions:(NSUInteger)numRegions {
    rdna4_device_convert_sparse_tile_regions(tileRegions, pixelRegions, tileSize, numRegions);
}

/* ---- Ray Tracing Acceleration Structures ---- */
- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor {
    return rdna4_rt_device_sizes(self, descriptor);
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size {
    return rdna4_rt_device_new_with_size(self, size);
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor {
    return rdna4_rt_device_new_with_descriptor(self, descriptor);
}

- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size {
    return rdna4_rt_device_heap_as_size_align_with_size(self, size);
}

- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithDescriptor:(MTLAccelerationStructureDescriptor *)desc {
    return rdna4_rt_device_heap_as_size_align_with_descriptor(self, desc);
}

/* ---- Binary Archives, Dynamic Libraries, Arguments, Fast IO, & LogState ---- */
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor
                                                 error:(NSError **)error {
    if (error) *error = nil;
    return (id<MTLBinaryArchive>)[[RDNA4BinaryArchive alloc] initWithDevice:self descriptor:descriptor error:error];
}

- (id)newArchiveWithURL:(NSURL *)url error:(NSError **)error {
    if (error) *error = nil;
#if __has_include(<Metal/MTL4Archive.h>)
    if (@available(macOS 26.0, *)) {
        return rdna4_mtl4_archive_new(self, url, error);
    }
#endif
    if (error) {
        *error = [NSError errorWithDomain:MTLBinaryArchiveDomain
                                     code:MTLBinaryArchiveErrorInvalidFile
                                 userInfo:@{ NSLocalizedDescriptionKey: @"Metal 4 archives unavailable on this OS" }];
    }
    return nil;
}

- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError **)error {
    if (error) *error = nil;
    return (id<MTLDynamicLibrary>)[[RDNA4DynamicLibrary alloc] initWithDevice:self library:library error:error];
}

- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error {
    if (error) *error = nil;
    return (id<MTLDynamicLibrary>)[[RDNA4DynamicLibrary alloc] initWithDevice:self url:url error:error];
}

- (id)newIndirectArgumentBufferLayoutWithStructType:(MTLStructType *)type {
    return [[RDNA4ArgumentLayout alloc] initWithType:type device:self depth:0u];
}

- (id)newArgumentEncoderWithLayout:(id)layout {
    if (![layout isKindOfClass:RDNA4ArgumentLayout.class]) return nil;
    return [[RDNA4ArgumentEncoder alloc] initWithLayout:layout device:self];
}

- (id)newIndirectArgumentEncoderWithLayout:(id)layout {
    return [self newArgumentEncoderWithLayout:layout];
}

- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)arguments {
    RDNA4ArgumentLayout *layout = [[RDNA4ArgumentLayout alloc] initWithArguments:arguments device:self];
    return (id<MTLArgumentEncoder>)[self newArgumentEncoderWithLayout:layout];
}

- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)binding API_AVAILABLE(macos(13.0)) {
    if (!binding || binding.type != MTLBindingTypeBuffer || !binding.bufferStructType) return nil;
    return (id<MTLArgumentEncoder>)[self newArgumentEncoderWithLayout:
        [self newIndirectArgumentBufferLayoutWithStructType:binding.bufferStructType]];
}

- (id)newIOFileHandleWithURL:(NSURL *)url error:(NSError **)error {
    if (error) *error = nil;
    return [[RDNA4IOFileHandle alloc] initWithDevice:self url:url compressionMethod:0 compressed:NO error:error];
}

- (id)newIOFileHandleWithURL:(NSURL *)url compressionMethod:(NSInteger)method error:(NSError **)error {
    if (error) *error = nil;
    return [[RDNA4IOFileHandle alloc] initWithDevice:self url:url compressionMethod:method compressed:YES error:error];
}

- (id)newIOHandleWithURL:(NSURL *)url error:(NSError **)error {
    return [self newIOFileHandleWithURL:url error:error];
}

- (id)newIOHandleWithURL:(NSURL *)url compressionMethod:(NSInteger)method error:(NSError **)error {
    return [self newIOFileHandleWithURL:url compressionMethod:method error:error];
}

- (id)newIOCommandQueueWithDescriptor:(id)descriptor error:(NSError **)error {
    if (error) *error = nil;
    return [[RDNA4IOCommandQueue alloc] initWithDevice:self descriptor:descriptor error:error];
}

- (id)newLogStateWithDescriptor:(id)descriptor error:(NSError **)error {
    if (error) *error = nil;
    return rdna4_device_new_log_state(self, descriptor, error);
}

/* ---- States, Sync, & Residency ---- */
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc {
    rdna4_radv_open(NULL);
    return (id<MTLSamplerState>)[[RDNA4SamplerState alloc] initWithDevice:self descriptor:desc];
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)desc {
    return (id<MTLDepthStencilState>)[[RDNA4DepthStencilState alloc] initWithDevice:self descriptor:desc];
}

- (id<MTLFence>)newFence {
    return (id<MTLFence>)[[RDNA4Fence alloc] initWithDevice:self];
}

- (id<MTLResidencySet>)newResidencySetWithDescriptor:(MTLResidencySetDescriptor *)desc error:(NSError **)err {
    if (err) *err = nil;
    return (id<MTLResidencySet>)[[RDNA4ResidencySet alloc] initWithDevice:self descriptor:desc error:err];
}

/* Metal Mac2 L13 limit: raster_order_group(N) supports 8 groups (0..7).
 * Apple's AIR frontend accepts >= 8 at source compile time, so reject out-of-range
 * group indices up front while skipping comments and string literals. */
static BOOL gm_msl_has_invalid_rog_index(NSString *source) {
    const char *s = [source UTF8String];
    if (!s) return NO;
    static const char kTok[] = "raster_order_group";
    const size_t kTokLen = sizeof(kTok) - 1u;
    for (const char *p = s; *p; ) {
        if (p[0] == '/' && p[1] == '/') {
            p += 2;
            while (*p && *p != '\n') ++p;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) ++p;
            if (*p) p += 2;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            while (*p && *p != q) {
                if (*p == '\\' && p[1]) p += 2;
                else ++p;
            }
            if (*p) ++p;
            continue;
        }
        if (*p == 'r' && strncmp(p, kTok, kTokLen) == 0) {
            const BOOL leftOk = (p == s) || !(isalnum((unsigned char)p[-1]) || p[-1] == '_');
            const char *q = p + kTokLen;
            const BOOL rightOk = !(isalnum((unsigned char)*q) || *q == '_');
            if (leftOk && rightOk) {
                while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
                if (*q == '(') {
                    ++q;
                    while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
                    if (isdigit((unsigned char)*q)) {
                        unsigned long val = 0ul;
                        while (isdigit((unsigned char)*q)) {
                            if (val < 1000ul) val = val * 10ul + (unsigned long)(*q - '0');
                            ++q;
                        }
                        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
                        if (*q == ')' && val >= 8ul) return YES;
                    }
                }
            }
            p += kTokLen;
            continue;
        }
        ++p;
    }
    return NO;
}

/* ---- Libraries (delegating to Apple Metal compiler with live hardware-keyed MSL cache) ---- */
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error {
    if (error) *error = nil;
    if (!source) return [super newLibraryWithSource:source options:options error:error];
    if (gm_msl_has_invalid_rog_index(source)) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                         code:MTLLibraryErrorCompileFailure
                                     userInfo:@{ NSLocalizedDescriptionKey:
                                                     @"raster_order_group index must be less than 8" }];
        }
        return nil;
    }

    char keyHex[65] = { 0 };
    if (!gm_build_msl_key(self, source, options, keyHex)) {
        return [super newLibraryWithSource:source options:options error:error];
    }

    uintptr_t cachedHandle = 0;
    garnet_msl_acquire_t acq = garnet_msl_cache_acquire(&_mslCache, keyHex, &cachedHandle);
    if (acq == GARNET_MSL_ACQUIRE_HIT && cachedHandle) {
        id<MTLLibrary> hit = (id<MTLLibrary>)CFBridgingRelease((CFTypeRef)(void *)cachedHandle);
        if (error) *error = nil;
        return hit;
    }

    /* Optional disk AIR metallib lookup before invoking Apple's MSL compiler. */
    id<MTLLibrary> lib = nil;
    const BOOL diskOff = garnet_msl_disk_cache_disabled(garnet_getenv("GARNET_NO_MSL_DISK_CACHE")) ? YES : NO;
    if (!diskOff && _mslCacheDir[0] == '/') {
        uint8_t *raw = NULL;
        size_t rawLen = 0u;
        if (garnet_msl_disk_read_entry(_mslCacheDir, keyHex, &raw, &rawLen, 0u) && raw && rawLen) {
            dispatch_data_t dd = dispatch_data_create(raw, rawLen,
                                                      dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
                                                      DISPATCH_DATA_DESTRUCTOR_FREE);
            NSError *loadErr = nil;
            lib = [super newLibraryWithData:dd error:&loadErr];
        }
    }

    if (!lib) {
        lib = [super newLibraryWithSource:source options:options error:error];
        if (lib && !diskOff && RDNA4R.cachePlan.disk_writes_allowed &&
            RDNA4R.cachePlan.cache_root[0] == '/') {
            id rawData = rdna4x_prop(lib, "bitcodeData");
            if (![rawData isKindOfClass:NSData.class]) rawData = rdna4x_prop(lib, "serializedData");
            if ([rawData isKindOfClass:NSData.class] && [(NSData *)rawData length] > 0u) {
                (void)garnet_msl_disk_write_entry(RDNA4R.cachePlan.cache_root,
                                                  _mslDeviceTag[0] ? _mslDeviceTag : RDNA4R.osVersion,
                                                  keyHex, [(NSData *)rawData bytes], [(NSData *)rawData length]);
            }
        }
    }

    if (acq == GARNET_MSL_ACQUIRE_COMPILE_LEADER) {
        garnet_msl_cache_complete(&_mslCache, keyHex,
                                  lib ? (uintptr_t)(__bridge void *)lib : 0u,
                                  lib != nil ? 1 : 0);
    }
    return lib;
}

- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options
           completionHandler:(MTLNewLibraryCompletionHandler)completionHandler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLLibrary> lib = [self newLibraryWithSource:source options:options error:&err];
        if (completionHandler) completionHandler(lib, err);
    });
}

- (id<MTLLibrary>)newDefaultLibrary {
    id<MTLLibrary> lib = [super newDefaultLibrary];
    if (lib) rdna4_pretranslate_enqueue_library(lib);
    return lib;
}

- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    id<MTLLibrary> lib = [super newDefaultLibraryWithBundle:bundle error:error];
    if (lib) rdna4_pretranslate_enqueue_library(lib);
    return lib;
}

- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
    id<MTLLibrary> lib = [super newLibraryWithData:data error:error];
    if (lib) rdna4_pretranslate_enqueue_library(lib);
    return lib;
}

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath error:(NSError **)error {
    id<MTLLibrary> lib = [super newLibraryWithFile:filepath error:error];
    if (lib) rdna4_pretranslate_enqueue_library(lib);
    return lib;
}

- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    if (error) *error = nil;
#if __has_include(<Metal/MTL4MachineLearningPipeline.h>) && \
    __has_include(<Metal/MTL4MachineLearningCommandEncoder.h>) && \
    __has_include(<Metal/MTL4ArgumentTable.h>) && \
    __has_include(<Metal/MTL4Compiler.h>)
    if (@available(macOS 26.0, *)) {
        BOOL handled = NO;
        id<MTLLibrary> mlLib = rdna4_mtl4_ml_load_library_url(
            (id<MTLDevice>)self, url,
            ^id<MTLLibrary> _Nullable(NSError * _Nullable * _Nullable superErr) {
                return [super newLibraryWithURL:url error:superErr];
            },
            &handled, error);
        if (handled) {
            if (mlLib) rdna4_pretranslate_enqueue_library(mlLib);
            return mlLib;
        }
    }
#endif
    id<MTLLibrary> lib = [super newLibraryWithURL:url error:error];
    if (lib) rdna4_pretranslate_enqueue_library(lib);
    return lib;
}

/* ---- Render, Mesh, & Compute Pipelines ---- */
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)err {
    if (err) *err = nil;
    rdna4_radv_open(NULL);
    return (id<MTLRenderPipelineState>)[[RDNA4RenderPipelineState alloc] initWithDevice:self descriptor:d noFallback:NO error:err];
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)refl
                                                             error:(NSError **)err {
    if (err) *err = nil;
    if (refl) *refl = nil;
    rdna4_radv_open(NULL);
    id<MTLRenderPipelineState> pso = (id<MTLRenderPipelineState>)[[RDNA4RenderPipelineState alloc]
        initWithDevice:self descriptor:d options:(NSUInteger)options noFallback:NO error:err];
    if (!pso || !((NSUInteger)options & 3u)) return pso;
    MTLRenderPipelineReflection *built = [pso respondsToSelector:@selector(reflection)]
        ? ((MTLRenderPipelineReflection *(*)(id, SEL))objc_msgSend)(pso, @selector(reflection))
        : nil;
    if (!built) {
        built = gm_build_render_reflection(self, d, ((NSUInteger)options | 3u), err);
        if (!built) return nil;
        if ([pso respondsToSelector:@selector(rdna4SetReflection:)]) {
            ((void (*)(id, SEL, id))objc_msgSend)(pso, @selector(rdna4SetReflection:), built);
            if ([pso respondsToSelector:@selector(reflection)]) {
                built = ((MTLRenderPipelineReflection *(*)(id, SEL))objc_msgSend)(pso, @selector(reflection)) ?: built;
            }
        }
    }
    if (refl) *refl = built;
    return pso;
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
    MTLRenderPipelineDescriptor *saved = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:saved error:&err];
        if (handler) handler(pso, err);
    });
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                                     options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    MTLRenderPipelineDescriptor *saved = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        MTLAutoreleasedRenderPipelineReflection refl = nil;
        id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:saved options:options reflection:&refl error:&err];
        if (handler) handler(pso, refl, err);
    });
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(id)d
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)refl
                                                                 error:(NSError **)err {
    if (err) *err = nil;
    return (id<MTLRenderPipelineState>)rdna4_mesh_device_new_pipeline(self, d, (NSUInteger)options, refl, err);
}

- (void)newRenderPipelineStateWithMeshDescriptor:(id)d
                                         options:(MTLPipelineOption)options
                               completionHandler:(void (^)(id<MTLRenderPipelineState>, MTLRenderPipelineReflection *, NSError *))handler {
    rdna4_mesh_device_new_pipeline_async(self, d, (NSUInteger)options, ^(id pso, id refl, NSError *err) {
        if (handler) handler((id<MTLRenderPipelineState>)pso, (MTLRenderPipelineReflection *)refl, err);
    });
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(id)d
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLRenderPipelineReflection **)refl
                                                                 error:(NSError **)err {
    if (err) *err = nil;
    return rdna4_tile_device_new_pipeline(self, d, (NSUInteger)options, refl, err);
}

- (void)newRenderPipelineStateWithTileDescriptor:(id)d
                                         options:(MTLPipelineOption)options
                               completionHandler:(void (^)(id<MTLRenderPipelineState>, MTLRenderPipelineReflection *, NSError *))handler {
    rdna4_tile_device_new_pipeline_async(self, d, (NSUInteger)options, ^(id pso, id refl, NSError *err) {
        if (handler) handler((id<MTLRenderPipelineState>)pso, (MTLRenderPipelineReflection *)refl, err);
    });
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)err {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = fn;
    return [self newComputePipelineStateWithDescriptor:d options:0 reflection:NULL error:err];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)refl
                                                             error:(NSError **)err {
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    d.computeFunction = fn;
    return [self newComputePipelineStateWithDescriptor:d options:options reflection:refl error:err];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d
                                                               error:(NSError **)err {
    return [self newComputePipelineStateWithDescriptor:d options:0 reflection:NULL error:err];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)refl
                                                               error:(NSError **)err {
    /* MRC/C++ callers (e.g. Adobe Premiere Pro) pass uninitialized stack slots for &error and check `error != nil` even when pso != nil. */
    if (err) *err = nil;
    if (refl) *refl = nil;
    id<MTLFunction> fn = d ? d.computeFunction : nil;
    if (!d || !fn) {
        if (err) *err = rdna4_err(61, @"compute pipeline descriptor missing computeFunction");
        return nil;
    }
    rdna4_radv_open(NULL);
    const NSUInteger devMaxThreads = rdna4_device_caps().invocations;
    const NSUInteger reqMaxThreads = d.maxTotalThreadsPerThreadgroup;
    const NSUInteger effMaxThreads = (reqMaxThreads > 0u && reqMaxThreads < devMaxThreads) ? reqMaxThreads : devMaxThreads;
    const BOOL openCLMode = rdna4x_bool_prop(d, "openCLModeEnabled");
    const BOOL cacheEligible = ((((NSUInteger)options & ~3u) == 0u) &&
                                rdna4_linked_functions_empty(d.linkedFunctions) &&
                                !d.preloadedLibraries.count &&
                                !d.binaryArchives.count && !d.stageInputDescriptor &&
                                !d.supportIndirectCommandBuffers &&
                                rdna4_lk_for(fn) == nil) ? YES : NO;
    if (cacheEligible) {
        RDNA4ComputePipelineState *cached = rdna4_compute_pso_cache_get_keyed_ex(
            self, fn, d.label, effMaxThreads, openCLMode);
        if (cached) {
            if ((NSUInteger)options & 3u) {
                MTLComputePipelineReflection *built = [cached reflection];
                if (!built) {
                    built = gm_build_compute_reflection(
                        self, fn, d.stageInputDescriptor, openCLMode, ((NSUInteger)options | 3u), err);
                    if (!built) return nil;
                    [cached rdna4SetReflection:built];
                    built = [cached reflection] ?: built;
                }
                if (refl) *refl = built;
            }
            return (id<MTLComputePipelineState>)cached;
        }
    }
    RDNA4_LK_SCOPE;
    rdna4x_linkage_compute(d);
    NSError *lkErr = rdna4_lk_error(fn);
    if (lkErr) {
        if (err) *err = lkErr;
        return nil;
    }
    if (!((NSUInteger)options & RDNA4_PIPELINE_OPT_FAIL_ON_ARCHIVE_MISS)) {
        const uint64_t computeDeadline = rdna4_is_ws() ? (rdna4_now() + UINT64_C(2000000000)) : UINT64_MAX;
        NSError *xlErr = nil;
        if (!rdna4x_translate_fn_with_samples_out(fn, "kernel", computeDeadline, NULL, NULL, &xlErr)) {
            if (!rdna4_spv_lookup_raw(fn, "kernel", 0u, NULL, NULL, NULL, NULL)) {
                if (err) *err = xlErr ?: rdna4_err(62, @"compute shader translation failed");
                return nil;
            }
        }
    }
    RDNA4ComputePipelineState *pso = [[RDNA4ComputePipelineState alloc]
        initWithDevice:self descriptor:d options:(NSUInteger)options error:err];
    if (!pso) return nil;
    if ((NSUInteger)options & 3u) {
        const NSUInteger reflOpts = cacheEligible ? ((NSUInteger)options | 3u) : (NSUInteger)options;
        MTLComputePipelineReflection *built = gm_build_compute_reflection(
            self, fn, d.stageInputDescriptor, openCLMode, reflOpts, err);
        if (!built) return nil;
        [pso rdna4SetReflection:built];
        if (refl) *refl = built;
    }
    if (cacheEligible) {
        rdna4_compute_pso_cache_put_keyed_ex(self, fn, d.label, effMaxThreads, openCLMode, pso);
    }
    return (id<MTLComputePipelineState>)pso;
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:fn error:&err];
        if (handler) handler(pso, err);
    });
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                                    options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        MTLAutoreleasedComputePipelineReflection refl = nil;
        id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:fn options:options reflection:&refl error:&err];
        if (handler) handler(pso, refl, err);
    });
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d
                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    MTLComputePipelineDescriptor *saved = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:saved error:&err];
        if (handler) handler(pso, err);
    });
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d
                                      options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    MTLComputePipelineDescriptor *saved = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        MTLAutoreleasedComputePipelineReflection refl = nil;
        id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:saved options:options reflection:&refl error:&err];
        if (handler) handler(pso, refl, err);
    });
}

- (rdna4dc_caps)rdna4MemoryCaps {
    if (!RDNA4R.ok && !_nativeMemoryValid && !gm_device_mock_or_test_mode()) {
        [self lazyInitialize];
    }
    if (RDNA4R.ok) return rdna4_device_caps();
    return _nativeMemoryValid ? rdna4dc_from_native_memory(&_nativeMemory, _ws ? 1 : 0) : _caps;
}

- (rdna4_gather_caps)rdna4GatherCaps {
    return rdna4_gather_caps_from_vulkan(RDNA4R.ok ? 1 : 0,
                                         RDNA4R.ok ? RDNA4R.lim.minTexelGatherOffset : -8,
                                         RDNA4R.ok ? RDNA4R.lim.maxTexelGatherOffset : 7u);
}

- (NSDictionary *)performanceStatistics {
    CFMutableDictionaryRef match = _regId
        ? IORegistryEntryIDMatching(_regId)
        : IOServiceMatching("GarnetAccelerator");
    io_service_t svc = match ? IOServiceGetMatchingService(kIOMainPortDefault, match) : IO_OBJECT_NULL;
    if (svc == IO_OBJECT_NULL) return nil;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop || CFGetTypeID(prop) != CFDictionaryGetTypeID()) {
        if (prop) CFRelease(prop);
        return nil;
    }
    return CFBridgingRelease(prop);
}

RDNA4_DNR(GarnetDevice)

@end
