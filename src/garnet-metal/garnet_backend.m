/*
 * garnet_backend.m - Production ObjC ABI shell over core/gm_gate_policy,
 * core/gm_vk_device, and core/gm_shader_cache persistent cache management.
 * Populates the full RADV gm_vk_dispatch_t table via dlopen/vkGet*ProcAddr,
 * manages live PCI/OS identity, one-shot submissions, and pipeline cache I/O.
 */
#include "garnet_argument_limit_snapshot_impl.h"

#ifndef GARNET_ARGUMENT_LIMIT_SNAPSHOT_ONLY

#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_shaders_internal.h"
#include <dlfcn.h>
#include <limits.h>
#ifdef __APPLE__
#include <IOKit/IOKitLib.h>
#include <os/log.h>
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define GARNET_NOGPL_FILE "/private/tmp/garnet-nogpl"

GARNET_INTERNAL RDNA4RuntimeFacade RDNA4R;
GARNET_INTERNAL RDNA4PoolFacade RDNA4P;

GARNET_INTERNAL _Atomic uint64_t rdna4_alloc_total = 0;
GARNET_INTERNAL _Atomic uint64_t rdna4_vram_alloc_total = 0;
GARNET_INTERNAL _Atomic uint64_t rdna4_heap_reserved = 0;
GARNET_INTERNAL _Atomic uint64_t rdna4_pipes_new = 0;
GARNET_INTERNAL _Atomic int      rdna4_submit_fault = VK_SUCCESS;
static _Atomic uint32_t          g_ioAccelLinearStorageMask = 0u;
GARNET_INTERNAL garnet_res_waiter_t RDNA4ResWait = GARNET_RES_WAITER_INIT;
GARNET_INTERNAL PFN_vkCmdSetSampleLocationsEXT rdna4_vkCmdSetSampleLocationsEXT = NULL;
GARNET_INTERNAL PFN_vkCmdSetDepthWriteEnable  rdna4_vkCmdSetDepthWriteEnable  = NULL;
GARNET_INTERNAL PFN_vkCmdSetDepthCompareOp    rdna4_vkCmdSetDepthCompareOp    = NULL;
GARNET_INTERNAL PFN_vkCmdSetStencilTestEnable rdna4_vkCmdSetStencilTestEnable = NULL;
GARNET_INTERNAL struct rdna4t1_global T1;

#define GARNET_DEF_VK_PROC(name) GARNET_INTERNAL PFN_##name name = NULL;
GARNET_VK_PROC_LIST(GARNET_DEF_VK_PROC)
#undef GARNET_DEF_VK_PROC

GARNET_INTERNAL BOOL rdna4_heap_reserve_capacity(uint64_t bytes, uint64_t budget) {
    uint64_t cur = atomic_load_explicit(&rdna4_heap_reserved, memory_order_relaxed);
    for (;;) {
        if (bytes > budget || cur > budget - bytes) return NO;
        if (atomic_compare_exchange_weak_explicit(&rdna4_heap_reserved, &cur, cur + bytes,
                                                  memory_order_acq_rel, memory_order_relaxed)) {
            return YES;
        }
    }
}

GARNET_INTERNAL int rdna4_fence_wait_slice(void *ctx, uint64_t sliceNs) {
    rdna4_fence_wait_ctx *w = (rdna4_fence_wait_ctx *)ctx;
    if (!w || !RDNA4R.ok || !RDNA4R.coreDev.vk.wait_for_fences) return (int)VK_ERROR_DEVICE_LOST;
    return (int)RDNA4R.coreDev.vk.wait_for_fences(RDNA4R.dev, 1u, &w->fence, VK_TRUE, sliceNs);
}

GARNET_INTERNAL void rdna4_fence_wait_pending(void *ctx, int slices) {
    rdna4_fence_wait_ctx *w = (rdna4_fence_wait_ctx *)ctx;
    RDNA4LOG_WARN("fence wait pending: cbid=%llu slices=%d",
                  w ? (unsigned long long)w->cbid : 0ull, slices);
}

static gm_seatbelt_latch_t g_seatbeltLatch = { 0 };
static gm_admission_t      g_admission;
static pthread_once_t      g_gateOnce = PTHREAD_ONCE_INIT;
static pthread_mutex_t     g_radvOpenMu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic bool        g_radvOpenDone = false;
static _Atomic uint64_t    g_nextResUid = 1;
static void               *g_radvHandle = NULL;
static BOOL                g_verboseOn = NO;
static VkCommandPool       g_oneshotPool = VK_NULL_HANDLE;
static pthread_mutex_t     g_oneshotMu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t            g_lastPcSaveNs = 0;
static _Atomic size_t      g_cachedPcBlobSz = 0;
static _Atomic uint64_t    g_lastVramTickNs = 0;
static _Atomic int         g_vramTickActive = 0;
static rdna4dc_matrix_caps g_matrixCaps = { 0 };

#define GM_VRAM_PRESSURE_REFRESH_NS UINT64_C(500000000)

static void gm_query_os_version(char *out, size_t cap) {
    if (!out || !cap) return;
    size_t sz = cap - 1u;
    if (sysctlbyname("kern.osversion", out, &sz, NULL, 0) == 0 && sz > 0u) {
        out[sz < cap ? sz : (cap - 1u)] = '\0';
        return;
    }
    snprintf(out, cap, "unknown");
}

static void gm_darwin_canonicalize_dir(const char *raw, char *buf, size_t cap) {
    char resolved[PATH_MAX];
    if (raw && raw[0] == '/' && realpath(raw, resolved) != NULL) {
        snprintf(buf, cap, "%s", resolved);
    } else if (raw) {
        snprintf(buf, cap, "%s", raw);
    }
}

static int gm_darwin_user_cache_dir(void *ctx, char *buf, size_t cap) {
    (void)ctx;
    if (!buf || !cap) return -1;
    const char *testUc = getenv("GARNET_TEST_USERCACHE");
    if (testUc && testUc[0]) {
        gm_darwin_canonicalize_dir(testUc, buf, cap);
        return 0;
    }
#ifdef _CS_DARWIN_USER_CACHE_DIR
    char raw[PATH_MAX];
    size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, raw, sizeof(raw));
    if (n > 0u && n < sizeof(raw)) {
        /* Resolve macOS /var -> /private/var symlink so gm_cache_mkdir_p_nosym succeeds. */
        gm_darwin_canonicalize_dir(raw, buf, cap);
        return 0;
    }
#endif
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char rawHome[PATH_MAX];
        int hn = snprintf(rawHome, sizeof(rawHome), "%s/Library/Caches", home);
        if (hn > 0 && (size_t)hn < sizeof(rawHome)) {
            gm_darwin_canonicalize_dir(rawHome, buf, cap);
            return 0;
        }
    }
    return -1;
}

static int gm_darwin_temp_dir(void *ctx, char *buf, size_t cap) {
    (void)ctx;
    if (!buf || !cap) return -1;
    const char *t = getenv("TMPDIR");
    gm_darwin_canonicalize_dir((t && t[0]) ? t : "/private/tmp", buf, cap);
    return 0;
}

static int gm_darwin_bundle_res_dir(void *ctx, char *buf, size_t cap) {
    (void)ctx;
    if (!buf || !cap) return -1;
    NSBundle *b = [NSBundle bundleForClass:GarnetDevice.class];
    NSString *rp = b.resourcePath;
    if (!rp.length) return -1;
    snprintf(buf, cap, "%s", rp.UTF8String);
    return 0;
}

static void gm_pc_refresh_cached_blob_size(void) {
    if (!RDNA4R.coreDev.cache_path[0]) return;
    struct stat st;
    if (stat(RDNA4R.coreDev.cache_path, &st) == 0 && st.st_size > 0) {
        atomic_store_explicit(&g_cachedPcBlobSz, (size_t)st.st_size, memory_order_relaxed);
    }
}

static void gm_darwin_dispatch_bg(void *ctx, void (*fn)(void *), void *arg) {
    (void)ctx;
    if (!fn) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0), ^{
#ifdef __APPLE__
        (void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_THROTTLE);
#endif
        fn(arg);
        gm_pc_refresh_cached_blob_size();
    });
}

#ifdef __APPLE__
static BOOL gm_ioreg_read_u64(io_registry_entry_t entry, CFStringRef key, uint64_t *out) {
    if (!entry || !key || !out) return NO;
    CFTypeRef prop = IORegistryEntrySearchCFProperty(
        entry, kIOServicePlane, key, kCFAllocatorDefault,
        kIORegistryIterateRecursively | kIORegistryIterateParents);
    if (!prop) return NO;
    BOOL ok = NO;
    if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
        int64_t v = 0;
        if (CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt64Type, &v) && v > 0) {
            *out = (uint64_t)v;
            ok = YES;
        }
    } else if (CFGetTypeID(prop) == CFDataGetTypeID()) {
        CFDataRef data = (CFDataRef)prop;
        CFIndex len = CFDataGetLength(data);
        const uint8_t *b = CFDataGetBytePtr(data);
        if (len >= 8 && b) {
            uint64_t v = 0;
            for (int i = 0; i < 8; ++i) v |= ((uint64_t)b[i] << (i * 8));
            *out = v;
            ok = (v > 0);
        } else if (len >= 4 && b) {
            uint32_t v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                         ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
            *out = (uint64_t)v;
            ok = (v > 0);
        }
    }
    CFRelease(prop);
    return ok;
}

static void gm_darwin_service_order(const char *out[2]) {
    /* Non-WindowServer non-root callers (especially sandboxed apps) probe GarnetAccelerator first
     * so Seatbelt does not log a benign denial on GarnetDriver before falling back cleanly. */
    if (!rdna4_is_ws() && geteuid() != 0) {
        out[0] = "GarnetAccelerator";
        out[1] = "GarnetDriver";
    } else {
        out[0] = "GarnetDriver";
        out[1] = "GarnetAccelerator";
    }
}

static int gm_darwin_query_bar0_bytes(void *ctx, uint64_t *out_bar0, uint64_t *out_vram) {
    (void)ctx;
    if (out_bar0) *out_bar0 = 0ull;
    if (out_vram) *out_vram = 0ull;

    /* macOS 26 com.apple.WebKit.GPU Seatbelt profile denies iokit-get-properties on
     * GarnetDriver/GarnetAccelerator; skip directly to Vulkan mem_props fallback in gm_vk_device_open. */
    const char *pname = getprogname();
    if (pname && strncmp(pname, "com.apple.WebKit.GPU", 20u) == 0) {
        return -1;
    }

    /* Keep GarnetDriver first so ReBAR,BAR0,CurrentMB is read directly instead of stopping on
     * GarnetAccelerator's reserve-adjusted Garnet,MemoryCaps.visible fallback. */
    static const char *const kServices[2] = { "GarnetDriver", "GarnetAccelerator" };
    gm_bar0_probe_sample_t samples[2];
    memset(samples, 0, sizeof(samples));
    size_t nsamples = 0u;

    for (size_t i = 0u; i < 2u; ++i) {
        CFMutableDictionaryRef match = IOServiceMatching(kServices[i]);
        if (!match) continue;
        io_service_t svc = IOServiceGetMatchingService(0, match);
        if (svc == IO_OBJECT_NULL) continue;

        gm_bar0_probe_sample_t *s = &samples[nsamples++];
        uint64_t val = 0ull;
        if (gm_ioreg_read_u64(svc, CFSTR("ReBAR,BAR0,CurrentMB"), &val)) {
            s->rebar_bar0_bytes = val << 20;
        }
        if (gm_ioreg_read_u64(svc, CFSTR("VRAM,totalMB"), &val)) {
            s->vram_total_bytes = val << 20;
        } else if (gm_ioreg_read_u64(svc, CFSTR("VRAM,totalsize"), &val)) {
            s->vram_total_bytes = val;
        }
        if (s->rebar_bar0_bytes == 0ull || s->vram_total_bytes == 0ull) {
            CFTypeRef caps = IORegistryEntrySearchCFProperty(
                svc, kIOServicePlane, CFSTR(RDNA4DC_MEMORY_CAPS_PROPERTY),
                kCFAllocatorDefault, kIORegistryIterateParents);
            if (caps) {
                if (CFGetTypeID(caps) == CFDictionaryGetTypeID()) {
                    @autoreleasepool {
                        NSDictionary *dict = (__bridge NSDictionary *)caps;
                        uint64_t vis = [dict[@"visible"] unsignedLongLongValue];
                        uint64_t phys = [dict[@"physical"] unsignedLongLongValue];
                        if (vis > 0ull) s->caps_visible = vis;
                        if (phys > 0ull) s->caps_physical = phys;
                    }
                }
                CFRelease(caps);
            }
        }
        IOObjectRelease(svc);
        if (s->rebar_bar0_bytes > 0ull && (s->vram_total_bytes > 0ull || s->caps_physical > 0ull)) {
            break;
        }
    }

    uint64_t bar0 = 0ull;
    uint64_t vram = 0ull;
    bool ok = gm_vk_resolve_bar0_samples(samples, nsamples, &bar0, &vram);
    if (out_bar0) *out_bar0 = bar0;
    if (out_vram) *out_vram = vram;
    return ok ? 0 : -1;
}
#endif

#ifdef __APPLE__
static gm_platform_ops_t gm_default_platform(void);

typedef int (*gm_radv_get_conn_fn)(VkDevice dev, uint32_t *out_conn);

static gm_radv_get_conn_fn   g_radvGetConn = NULL;
static io_connect_t          g_grntConn = IO_OBJECT_NULL;
static BOOL                  g_grntConnOwned = NO;
static BOOL                  g_grntUseRadv = NO;
static IONotificationPortRef g_grntNotifyPort = NULL;
static dispatch_queue_t      g_grntNotifyQ = nil;
static pthread_mutex_t       g_grntMu = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    void (*cb)(void *refcon, int kr, uint64_t value);
    void *refcon;
} gm_grnt_async_box_t;

static void gm_grnt_mach_async_trampoline(void *refcon, IOReturn result, void *arg0, void *arg1) {
    gm_grnt_async_box_t *box = (gm_grnt_async_box_t *)refcon;
    if (!box) return;
    (void)arg1;
    uint64_t val = (uint64_t)(uintptr_t)arg0;
    void (*cb)(void *, int, uint64_t) = box->cb;
    void *userCtx = box->refcon;
    free(box);
    if (cb) cb(userCtx, (int)result, val);
}

static int gm_darwin_radv_grnt_call(void *ctx, uint32_t selector,
                                    const uint64_t *in_scalar, uint32_t in_cnt,
                                    uint64_t *out_scalar, uint32_t *out_cnt,
                                    void *out_struct, size_t *out_struct_sz) {
    (void)ctx;
    if (RDNA4R.dev == VK_NULL_HANDLE || !RDNA4R.radvRdna4nCall) {
        return (int)kIOReturnNotOpen;
    }
    return RDNA4R.radvRdna4nCall(RDNA4R.dev, selector,
                                 in_cnt ? in_scalar : NULL, in_cnt,
                                 NULL, 0u,
                                 out_scalar, out_cnt,
                                 out_struct, out_struct_sz);
}

static int gm_darwin_grnt_call(void *ctx, uint32_t selector,
                               const uint64_t *in_scalar, uint32_t in_cnt,
                               uint64_t *out_scalar, uint32_t *out_cnt,
                               void *out_struct, size_t *out_struct_sz) {
    (void)ctx;
    if (g_grntUseRadv && RDNA4R.dev != VK_NULL_HANDLE && RDNA4R.radvRdna4nCall) {
        return RDNA4R.radvRdna4nCall(RDNA4R.dev, selector,
                                     in_cnt ? in_scalar : NULL, in_cnt,
                                     NULL, 0u,
                                     out_scalar, out_cnt,
                                     out_struct, out_struct_sz);
    }
    if (g_grntConn == IO_OBJECT_NULL) return (int)kIOReturnNotOpen;
    uint32_t sc = (out_scalar && out_cnt) ? *out_cnt : 0u;
    size_t st = (out_struct && out_struct_sz) ? *out_struct_sz : 0u;
    kern_return_t kr = IOConnectCallMethod(
        g_grntConn, selector,
        in_cnt ? in_scalar : NULL, in_cnt,
        NULL, 0u,
        sc ? out_scalar : NULL, sc ? &sc : NULL,
        st ? out_struct : NULL, st ? &st : NULL);
    if (out_cnt) *out_cnt = sc;
    if (out_struct_sz) *out_struct_sz = st;
    return (int)kr;
}

static int gm_darwin_tier_call(void *ctx, uint32_t selector,
                               const uint64_t *sin, uint32_t nsin,
                               const void *stin, size_t stinsz,
                               uint64_t *sout, uint32_t *nsout,
                               void *stout, size_t *stoutsz) {
    (void)ctx;
    if (g_grntUseRadv && RDNA4R.dev != VK_NULL_HANDLE && RDNA4R.radvRdna4nCall) {
        return RDNA4R.radvRdna4nCall(RDNA4R.dev, selector,
                                     nsin ? sin : NULL, nsin,
                                     stinsz ? stin : NULL, stinsz,
                                     sout, nsout,
                                     stout, stoutsz);
    }
    if (g_grntConn == IO_OBJECT_NULL) return (int)kIOReturnNotOpen;
    uint32_t sc = (sout && nsout) ? *nsout : 0u;
    size_t st = (stout && stoutsz) ? *stoutsz : 0u;
    kern_return_t kr = IOConnectCallMethod(
        g_grntConn, selector,
        nsin ? sin : NULL, nsin,
        stinsz ? stin : NULL, stinsz,
        sc ? sout : NULL, sc ? &sc : NULL,
        st ? stout : NULL, st ? &st : NULL);
    if (nsout) *nsout = sc;
    if (stoutsz) *stoutsz = st;
    return (int)kr;
}

static int gm_darwin_tier_call_async(void *ctx, uint32_t selector,
                                     const uint64_t *sin, uint32_t nsin,
                                     uint64_t *sout, uint32_t *nsout,
                                     void (*cb)(void *refcon, int kr, uint64_t value),
                                     void *refcon) {
    (void)ctx;
    if (g_grntConn == IO_OBJECT_NULL || !g_grntNotifyPort || !cb) {
        return (int)kIOReturnNotReady;
    }
    gm_grnt_async_box_t *box = (gm_grnt_async_box_t *)calloc(1u, sizeof(*box));
    if (!box) return (int)kIOReturnNoMemory;
    box->cb = cb;
    box->refcon = refcon;

    io_async_ref64_t asyncRef = { 0 };
    asyncRef[kIOAsyncCalloutFuncIndex] = (uint64_t)(uintptr_t)gm_grnt_mach_async_trampoline;
    asyncRef[kIOAsyncCalloutRefconIndex] = (uint64_t)(uintptr_t)box;
    uint32_t sc = (sout && nsout) ? *nsout : 0u;
    kern_return_t kr = IOConnectCallAsyncScalarMethod(
        g_grntConn, selector,
        IONotificationPortGetMachPort(g_grntNotifyPort),
        asyncRef, kIOAsyncCalloutCount,
        nsin ? sin : NULL, nsin,
        sc ? sout : NULL, sc ? &sc : NULL);
    if (nsout) *nsout = sc;
    if (kr != KERN_SUCCESS || (sc >= 1u && sout && sout[0] != 0ull)) {
        /* On error or immediate already-signaled completion, no Mach callout will fire. */
        free(box);
    }
    return (int)kr;
}

static int gm_darwin_tier_map(void *ctx, uint32_t mem_handle, bool read_only,
                              void **out_addr, size_t *out_size) {
    (void)ctx;
    if (g_grntConn == IO_OBJECT_NULL || !out_addr || !out_size) return (int)kIOReturnBadArgument;
    if (!gm_grnt_map_handle_allowed(mem_handle)) return (int)kIOReturnNotPermitted;
    mach_vm_address_t addr = 0;
    mach_vm_size_t sz = 0;
    IOOptionBits opts = kIOMapAnywhere | (read_only ? kIOMapReadOnly : 0u);
    kern_return_t kr = IOConnectMapMemory64(g_grntConn, mem_handle, mach_task_self(), &addr, &sz, opts);
    if (kr != KERN_SUCCESS) return (int)kr;
    *out_addr = (void *)(uintptr_t)addr;
    *out_size = (size_t)sz;
    return 0;
}

static int gm_darwin_tier_unmap(void *ctx, uint32_t mem_handle, void *addr) {
    (void)ctx;
    if (g_grntConn == IO_OBJECT_NULL || !addr) return (int)kIOReturnBadArgument;
    return (int)IOConnectUnmapMemory64(g_grntConn, mem_handle, mach_task_self(),
                                       (mach_vm_address_t)(uintptr_t)addr);
}

static void gm_darwin_init_grnt_tiers(void) {
    pthread_mutex_lock(&g_grntMu);
    bool probed = false;

    /* Prefer RADV's already-open 'GRNT' session to avoid opening a second UC (which kernel
     * single-WS-slot isolation deterministically rejects in WindowServer with kReasonWsAlreadyOpen). */
    if (RDNA4R.dev != VK_NULL_HANDLE && RDNA4R.radvRdna4nCall != NULL) {
        g_grntUseRadv = YES;
        if (g_grntConn == IO_OBJECT_NULL && g_radvGetConn != NULL) {
            uint32_t borrowed = 0u;
            if (g_radvGetConn(RDNA4R.dev, &borrowed) == 0 && borrowed != 0u) {
                g_grntConn = (io_connect_t)borrowed;
                g_grntConnOwned = NO;
            }
        }
        gm_platform_ops_t plat = gm_default_platform();
        plat.grnt_call_fn = gm_darwin_grnt_call;
        if (gm_gate_probe_grnt(&plat, &RDNA4R.grntProbe)) {
            probed = true;
        } else {
            g_grntUseRadv = NO;
            if (!g_grntConnOwned) {
                g_grntConn = IO_OBJECT_NULL;
            }
        }
    }

    /* Standalone IOServiceOpen fallback ONLY outside WindowServer (or if RADV has no device),
     * preserving compatibility with standalone test harnesses and older Mesa builds. */
    if (!probed && (!rdna4_is_ws() || RDNA4R.dev == VK_NULL_HANDLE)) {
        if (g_grntConn == IO_OBJECT_NULL) {
            const char *kServices[2];
            gm_darwin_service_order(kServices);
            for (size_t i = 0u; i < 2u && g_grntConn == IO_OBJECT_NULL; ++i) {
                io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(kServices[i]));
                if (svc == IO_OBJECT_NULL) continue;
                io_connect_t conn = IO_OBJECT_NULL;
                kern_return_t kr = IOServiceOpen(svc, mach_task_self(), GARNETN_UC_TYPE, &conn);
                IOObjectRelease(svc);
                if (kr == KERN_SUCCESS && conn != IO_OBJECT_NULL) {
                    g_grntConn = conn;
                    g_grntConnOwned = YES;
                }
            }
        }
        if (g_grntConn != IO_OBJECT_NULL) {
            gm_platform_ops_t plat = gm_default_platform();
            plat.grnt_call_fn = gm_darwin_grnt_call;
            if (gm_gate_probe_grnt(&plat, &RDNA4R.grntProbe)) {
                probed = true;
            } else {
                if (g_grntConnOwned) {
                    IOServiceClose(g_grntConn);
                }
                g_grntConn = IO_OBJECT_NULL;
                g_grntConnOwned = NO;
            }
        }
    }

    if (probed) {
        const bool hasConn = (g_grntConn != IO_OBJECT_NULL);
        if (hasConn && !g_grntNotifyPort) {
            g_grntNotifyPort = IONotificationPortCreate(0);
            if (g_grntNotifyPort) {
                g_grntNotifyQ = dispatch_queue_create("org.garnet.metal.grnt-notify", DISPATCH_QUEUE_SERIAL);
                IONotificationPortSetDispatchQueue(g_grntNotifyPort, g_grntNotifyQ);
            }
        }
        gm_grnt_tier_ops_t tops = {
            .ctx = NULL,
            .call_method = gm_darwin_tier_call,
            .call_async_method = (hasConn && g_grntNotifyPort) ? gm_darwin_tier_call_async : NULL,
            .map_memory = hasConn ? gm_darwin_tier_map : NULL,
            .unmap_memory = hasConn ? gm_darwin_tier_unmap : NULL,
            .now_ns = gm_posix_now_ns,
        };
        (void)gm_seqno_page_attach(&RDNA4R.seqnoPage, &tops, RDNA4R.grntProbe.info_flags);
        gm_timeline_sync_init(&RDNA4R.timelineSync, &tops, RDNA4R.grntProbe.info_flags);
        gm_umq_session_init(&RDNA4R.umqSession, &tops, RDNA4R.grntProbe.info_flags);
        struct rdna4n_info infoSnap;
        memset(&infoSnap, 0, sizeof(infoSnap));
        infoSnap.flags = RDNA4R.grntProbe.info_flags;
        infoSnap.vram_pressure_level = RDNA4R.grntProbe.vram_pressure_level;
        infoSnap.vram_pressure_util_permille = RDNA4R.grntProbe.vram_pressure_util_permille;
        infoSnap.vram_free_bytes = RDNA4R.grntProbe.vram_free_bytes;
        infoSnap.vram_budget_bytes = RDNA4R.grntProbe.vram_budget_bytes;
        gm_vram_pressure_update(&RDNA4R.vramPressure, &infoSnap);
        atomic_store_explicit(&g_lastVramTickNs, gm_posix_now_ns(NULL), memory_order_relaxed);
    } else {
        gm_vram_pressure_init(&RDNA4R.vramPressure);
    }
    pthread_mutex_unlock(&g_grntMu);
}
#endif

#ifdef __APPLE__
extern int sandbox_check(pid_t pid, const char *operation, int type, ...);
#ifndef SANDBOX_FILTER_NONE
#define SANDBOX_FILTER_NONE     0
#endif
#ifndef SANDBOX_FILTER_PATH
#define SANDBOX_FILTER_PATH     1
#endif
#ifndef SANDBOX_CHECK_NO_REPORT
#define SANDBOX_CHECK_NO_REPORT 0x40000000
#endif
static int gm_darwin_sandbox_check(void *ctx, const char *op, const char *path) {
    (void)ctx;
    if (!op) return sandbox_check(getpid(), NULL, SANDBOX_FILTER_NONE);
    if (path && path[0]) {
        return sandbox_check(getpid(), op, SANDBOX_FILTER_PATH | SANDBOX_CHECK_NO_REPORT, path);
    }
    return sandbox_check(getpid(), op, SANDBOX_FILTER_NONE | SANDBOX_CHECK_NO_REPORT);
}
#endif

static gm_platform_ops_t gm_default_platform(void) {
    gm_platform_ops_t ops = gm_platform_posix_default();
    ops.user_cache_dir_fn = gm_darwin_user_cache_dir;
    ops.temp_dir_fn = gm_darwin_temp_dir;
    ops.bundle_res_dir_fn = gm_darwin_bundle_res_dir;
    ops.dispatch_bg_fn = gm_darwin_dispatch_bg;
#ifdef __APPLE__
    ops.sandbox_check_fn = gm_darwin_sandbox_check;
    ops.query_bar0_bytes_fn = gm_darwin_query_bar0_bytes;
#endif
    return ops;
}

static void gm_init_gate_once(void) {
    const char *v = getenv("GARNET_VERBOSE");
    g_verboseOn = (v && v[0] && v[0] != '0') ? YES : NO;

    NSBundle *mainBundle = [NSBundle mainBundle];
    const char *bundleId = mainBundle.bundleIdentifier ? mainBundle.bundleIdentifier.UTF8String : "";
    const char *prog = getprogname() ?: "";
    uid_t uid = geteuid();

    gm_platform_ops_t plat = gm_default_platform();
    gm_gate_evaluate_admission(&plat, &g_seatbeltLatch, prog, bundleId, (uint32_t)uid,
                               GM_PATH_KILL_PRIMARY,
                               GM_PATH_DENY_DIR_PRIMARY "/" GM_PATH_DENY_FILENAME,
                               GM_PATH_DENY_DIR_LEGACY "/" GM_PATH_DENY_FILENAME,
                               &g_admission);
    gm_query_os_version(RDNA4R.osVersion, sizeof(RDNA4R.osVersion));
}

GARNET_INTERNAL const char *garnet_getenv(const char *name) {
    const char *v = name ? getenv(name) : NULL;
    return (v && v[0]) ? v : NULL;
}

GARNET_INTERNAL BOOL rdna4_is_ws(void) {
    pthread_once(&g_gateOnce, gm_init_gate_once);
    return g_admission.proc_class == GM_PROC_WS;
}

GARNET_INTERNAL BOOL rdna4_allow(void) {
    pthread_once(&g_gateOnce, gm_init_gate_once);
    return g_admission.admitted ? YES : NO;
}

#ifdef __APPLE__
static int gm_darwin_reg_bool_prop(io_registry_entry_t entry, CFStringRef key) {
    if (!entry) return -1;
    CFTypeRef val = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!val) return -1;
    int res = -1;
    if (CFGetTypeID(val) == CFBooleanGetTypeID()) {
        res = CFBooleanGetValue((CFBooleanRef)val) ? 1 : 0;
    } else if (CFGetTypeID(val) == CFNumberGetTypeID()) {
        int64_t n = 0;
        if (CFNumberGetValue((CFNumberRef)val, kCFNumberSInt64Type, &n))
            res = (n != 0) ? 1 : 0;
    }
    CFRelease(val);
    return res;
}

static BOOL gm_darwin_reg_u32_prop(io_registry_entry_t entry, CFStringRef key, uint32_t *out) {
    if (!entry || !out) return NO;
    CFTypeRef val = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (!val) return NO;
    BOOL ok = NO;
    if (CFGetTypeID(val) == CFNumberGetTypeID()) {
        int64_t n = 0;
        if (CFNumberGetValue((CFNumberRef)val, kCFNumberSInt64Type, &n) && n >= 0 && n <= UINT32_MAX) {
            *out = (uint32_t)n;
            ok = YES;
        }
    }
    CFRelease(val);
    return ok;
}

static int gm_darwin_reg_display_active(uint32_t port) {
    return gm_darwin_reg_bool_prop((io_registry_entry_t)port, CFSTR("Garnet,DisplayActive"));
}

static int gm_darwin_transient_grnt_call(void *ctx, uint32_t selector,
                                         const uint64_t *in_sc, uint32_t in_cnt,
                                         uint64_t *out_sc, uint32_t *out_cnt,
                                         void *out_struct, size_t *out_struct_sz) {
    io_connect_t conn = ctx ? *(io_connect_t *)ctx : IO_OBJECT_NULL;
    if (conn == IO_OBJECT_NULL) return (int)kIOReturnNotOpen;
    kern_return_t kr;
    if (out_struct && out_struct_sz) {
        kr = IOConnectCallMethod(conn, selector, in_sc, in_cnt, NULL, 0,
                                 out_sc, out_cnt, out_struct, out_struct_sz);
    } else {
        kr = IOConnectCallScalarMethod(conn, selector, in_sc, in_cnt, out_sc, out_cnt);
    }
    return (int)kr;
}

static BOOL gm_darwin_probe_grnt_snapshot(gm_grnt_probe_t *out) {
    if (!out) return NO;
    memset(out, 0, sizeof(*out));
    if (RDNA4R.grntProbe.ok) {
        *out = RDNA4R.grntProbe;
        return YES;
    }
    if (RDNA4R.dev != VK_NULL_HANDLE && RDNA4R.radvRdna4nCall != NULL) {
        gm_platform_ops_t plat = gm_default_platform();
        plat.grnt_call_fn = gm_darwin_radv_grnt_call;
        if (gm_gate_probe_grnt(&plat, out)) return YES;
        if (rdna4_is_ws()) return NO;
    }
    const char *kServices[2];
    gm_darwin_service_order(kServices);
    for (size_t i = 0u; i < 2u; ++i) {
        io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(kServices[i]));
        if (svc == IO_OBJECT_NULL) continue;
        io_connect_t conn = IO_OBJECT_NULL;
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), GARNETN_UC_TYPE, &conn);
        IOObjectRelease(svc);
        if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) continue;
        gm_platform_ops_t plat = gm_default_platform();
        plat.ctx = &conn;
        plat.grnt_call_fn = gm_darwin_transient_grnt_call;
        bool ok = gm_gate_probe_grnt(&plat, out);
        IOServiceClose(conn);
        if (ok) return YES;
    }
    return NO;
}
#endif

GARNET_INTERNAL BOOL rdna4_kext_compatible_for_port(uint32_t port) {
#ifdef __APPLE__
    uint32_t kextBuild = 0u;
    BOOL hasBuild = NO;
    int dispActive = -1;
    int dispPipeScanout = -1;

    io_registry_entry_t accelEntry = (io_registry_entry_t)port;
    BOOL ownsAccel = NO;
    if (!accelEntry) {
        io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("GarnetAccelerator"));
        if (svc != IO_OBJECT_NULL) {
            accelEntry = (io_registry_entry_t)svc;
            ownsAccel = YES;
        }
    }
    if (accelEntry) {
        hasBuild = gm_darwin_reg_u32_prop(accelEntry, CFSTR("Garnet,KextBuild"), &kextBuild);
        dispActive = gm_darwin_reg_bool_prop(accelEntry, CFSTR("Garnet,DisplayActive"));
        dispPipeScanout = gm_darwin_reg_bool_prop(accelEntry, CFSTR("Garnet,DisplayPipeScanout"));
        if (ownsAccel) IOObjectRelease(accelEntry);
    }
    if (!hasBuild) {
        const char *kServices[2];
        gm_darwin_service_order(kServices);
        for (size_t i = 0u; i < 2u && !hasBuild; ++i) {
            io_service_t drv = IOServiceGetMatchingService(0, IOServiceMatching(kServices[i]));
            if (drv != IO_OBJECT_NULL) {
                hasBuild = gm_darwin_reg_u32_prop((io_registry_entry_t)drv, CFSTR("Garnet,Build"), &kextBuild);
                IOObjectRelease(drv);
            }
        }
    }

    if (!gm_gate_kext_build_compatible(hasBuild ? true : false, kextBuild,
                                       rdna4_is_ws() ? true : false,
                                       dispActive == 1,
                                       dispPipeScanout == 1)) {
        RDNA4LOG("incompatible kernel kext (build=%u hasBuild=%d dispActive=%d dispPipeScanout=%d; requires >= %u) — declining Metal device; update OpenCore EFI BootKC kexts",
                 kextBuild, hasBuild ? 1 : 0, dispActive, dispPipeScanout, GM_GRNT_MIN_KEXT_BUILD);
        return NO;
    }
#else
    (void)port;
#endif
    return YES;
}

GARNET_INTERNAL BOOL rdna4_headless(uint32_t port) {
    static BOOL v = YES;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
#ifdef __APPLE__
        int regDisplayActive = gm_darwin_reg_display_active(port);
        if (regDisplayActive == 1) {
            v = NO;
            return;
        }
        if (regDisplayActive == 0) {
            v = YES;
            return;
        }
        gm_grnt_probe_t probe;
        if (gm_darwin_probe_grnt_snapshot(&probe) &&
            gm_gate_abi_at_least(probe.abi_major, probe.abi_minor, 1u, 14u)) {
            v = (probe.info_flags & GM_GRNT_INFO_FLAG_DISPLAY_ACTIVE) != 0u ? NO : YES;
            return;
        }
#else
        (void)port;
#endif
        v = YES;
    });
    return v;
}

GARNET_INTERNAL uint64_t rdna4_now(void) {
    return gm_posix_now_ns(NULL);
}

GARNET_INTERNAL uint64_t rdna4_resource_uid(_Atomic uint64_t *slot) {
    if (!slot) return atomic_fetch_add_explicit(&g_nextResUid, 1ull, memory_order_relaxed);
    uint64_t cur = atomic_load_explicit(slot, memory_order_relaxed);
    if (cur != 0ull) return cur;
    uint64_t fresh = atomic_fetch_add_explicit(&g_nextResUid, 1ull, memory_order_relaxed);
    if (atomic_compare_exchange_strong_explicit(slot, &cur, fresh,
                                                memory_order_acq_rel, memory_order_relaxed))
        return fresh;
    return cur;
}

GARNET_INTERNAL uint64_t rdna4_managed_any_dirty_count(void) {
    return atomic_load_explicit(&RDNA4R.managedMgr.any_dirty_count, memory_order_acquire);
}

/* Throttled live VRAM pressure refresh, pool reap, and clean-only Managed VRAM demotion.
 * Callers must not hold any gm_mutex_t; acquires GM_LOCK_RANK_POOL internally without nesting. */
GARNET_INTERNAL void rdna4_vram_pressure_tick(uint64_t completedSerial, uint64_t nowNs, BOOL emergencyOom) {
    if (!RDNA4R.ok) return;
    if (!emergencyOom) {
        uint64_t prev = atomic_load_explicit(&g_lastVramTickNs, memory_order_relaxed);
        if (prev != 0ull && nowNs >= prev && (nowNs - prev) < GM_VRAM_PRESSURE_REFRESH_NS)
            return;
    }
    if (atomic_exchange_explicit(&g_vramTickActive, 1, memory_order_acq_rel) != 0)
        return;
    if (!emergencyOom) {
        uint64_t prev = atomic_load_explicit(&g_lastVramTickNs, memory_order_relaxed);
        if (prev != 0ull && nowNs >= prev && (nowNs - prev) < GM_VRAM_PRESSURE_REFRESH_NS) {
            atomic_store_explicit(&g_vramTickActive, 0, memory_order_release);
            return;
        }
    }
    atomic_store_explicit(&g_lastVramTickNs, nowNs, memory_order_relaxed);

#ifdef __APPLE__
    if ((g_grntUseRadv || g_grntConn != IO_OBJECT_NULL) && RDNA4R.grntProbe.has_vram_pressure) {
        struct rdna4n_info info;
        memset(&info, 0, sizeof(info));
        size_t infoSz = sizeof(info);
        if (gm_darwin_grnt_call(NULL, RDNA4N_SEL_QUERYINFO,
                                NULL, 0u, NULL, NULL,
                                &info, &infoSz) == 0 &&
            infoSz == sizeof(info) &&
            info.abi_version == GARNET_NATIVE_ABI_VERSION) {
            gm_vram_pressure_state_t nextVp;
            gm_vram_pressure_update(&nextVp, &info);
            RDNA4R.vramPressure = nextVp;
        }
    }
#endif

    const uint32_t effectivePressure = emergencyOom
        ? RDNA4N_VRAM_PRESSURE_CRITICAL
        : (RDNA4R.vramPressure.supported ? RDNA4R.vramPressure.level : RDNA4N_VRAM_PRESSURE_NORMAL);
    rdna4_vs_update_vram_pressure(effectivePressure);

    rdna4_mem_zero_poll();
    if (completedSerial) {
        gm_memory_pool_complete_serial(&RDNA4P.core, completedSerial);
    }
    uint64_t doneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    const bool pressureReap = RDNA4R.vramPressure.supported && RDNA4R.vramPressure.reap_recycled;
    const bool pressureShed = RDNA4R.vramPressure.supported && RDNA4R.vramPressure.shed_caches;
    if (RDNA4P.on) {
        /* Reap completed retirements and >2s idle blocks on every throttled tick; under VRAM
         * pressure or emergency OOM, shed all ready recycled blocks and empty slabs immediately. */
        uint64_t reapNowNs = (pressureReap || emergencyOom)
            ? (nowNs + GM_POOL_IDLE_RELEASE_NS + 1ull)
            : nowNs;
        gm_memory_pool_reap(&RDNA4P.core, doneSer, reapNowNs);
    }
    /* Evict idle (>2s) host-import and IOAccel VRAM/staging cache entries on every throttled tick
     * (or immediately on emergency OOM / pressure shed) after pool reap drops completed refcounts. */
    (void)rdna4_linimg_evict_idle((pressureShed || emergencyOom) ? UINT64_MAX : nowNs);
    (void)rdna4_ioaccel_vram_evict_idle(nowNs,
                                        (pressureShed || emergencyOom)
                                            ? RDNA4N_VRAM_PRESSURE_CRITICAL
                                            : effectivePressure);
    if (RDNA4R.managedMgr.vkd && RDNA4R.managedMgr.dualcopy_enabled) {
        /* Pass NULL sync_fn so background sweep demotes only clean idle Managed VRAM buffers. */
        (void)gm_managed_sweep_demote(&RDNA4R.managedMgr, doneSer, nowNs,
                                      (emergencyOom || pressureShed) ? true : false,
                                      NULL, NULL);
    }

    atomic_store_explicit(&g_vramTickActive, 0, memory_order_release);
}

static void gm_pool_poll_azero_cb(void *ctx) {
    (void)ctx;
    rdna4_mem_zero_poll();
}

static _Atomic int g_managedOomSweepActive = 0;

static VkResult gm_managed_vram_to_shadow_sync_cb(void *ctx, gm_managed_buf_t *buf) {
    (void)ctx;
    if (!buf || buf->vram_buf == VK_NULL_HANDLE || buf->shadow_buf == VK_NULL_HANDLE ||
        buf->length == 0ull || !RDNA4R.ok || !RDNA4R.coreDev.vk.cmd_copy_buffer) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const VkBuffer src = buf->vram_buf;
    const VkBuffer dst = buf->shadow_buf;
    const VkDeviceSize len = (VkDeviceSize)buf->length;
    BOOL ok = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        VkBufferCopy cp = { .srcOffset = 0u, .dstOffset = 0u, .size = len };
        RDNA4R.coreDev.vk.cmd_copy_buffer(cmd, src, dst, 1u, &cp);
        if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
            VkMemoryBarrier mb = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            };
            RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                   VK_PIPELINE_STAGE_HOST_BIT,
                                                   0u, 1u, &mb, 0u, NULL, 0u, NULL);
        }
    }, NULL);
    return ok ? VK_SUCCESS : VK_ERROR_DEVICE_LOST;
}

static bool gm_pool_oom_flush_cb(void *ctx, uint32_t mem_type, bool is_device_local) {
    (void)ctx;
    (void)mem_type;
    if (is_device_local) {
        bool freedAny = false;
        if (rdna4_ioaccel_vram_evict_all_sync() > 0u) {
            freedAny = true;
        }
        if (rdna4_linimg_flush_idle() > 0u) {
            freedAny = true;
        }
        if (RDNA4R.managedMgr.vkd && RDNA4R.managedMgr.dualcopy_enabled) {
            int expected = 0;
            if (atomic_compare_exchange_strong_explicit(&g_managedOomSweepActive, &expected, 1,
                                                        memory_order_acq_rel, memory_order_relaxed)) {
                uint64_t doneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
                uint64_t nowNs = rdna4_now();
                uint32_t dem = gm_managed_sweep_demote(&RDNA4R.managedMgr, doneSer, nowNs, true,
                                                       gm_managed_vram_to_shadow_sync_cb, NULL);
                if (dem > 0u) freedAny = true;
                atomic_store_explicit(&g_managedOomSweepActive, 0, memory_order_release);
            }
        }
        if (freedAny && RDNA4P.on) {
            uint64_t doneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
            gm_memory_pool_reap(&RDNA4P.core, doneSer, rdna4_now() + GM_POOL_IDLE_RELEASE_NS + 1ull);
        }
        return freedAny;
    }
    bool freedAny = false;
    if (rdna4_linimg_flush_idle() > 0u) freedAny = true;
    if (rdna4_ioaccel_vram_evict_all_sync() > 0u) freedAny = true;
    uint64_t doneSer = RDNA4P.on
        ? atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire)
        : 0ull;
    if (RDNA4R.bytesPool.initialized && gm_bytes_pool_drain_idle(&RDNA4R.bytesPool, doneSer) > 0u) {
        freedAny = true;
    }
    if (freedAny && RDNA4P.on) {
        doneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
        gm_memory_pool_reap(&RDNA4P.core, doneSer, rdna4_now() + GM_POOL_IDLE_RELEASE_NS + 1ull);
    }
    return freedAny;
}

GARNET_INTERNAL void rdna4_verbose_log(const char *fmt, ...) {
    if (!g_verboseOn || !fmt) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

GARNET_INTERNAL void rdna4_diag_log(const char *fmt, ...) {
    if (!fmt) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
#ifdef __APPLE__
    static os_log_t s_diagLog = NULL;
    static dispatch_once_t s_diagOnce;
    dispatch_once(&s_diagOnce, ^{ s_diagLog = os_log_create("org.garnet.metal", "diag"); });
    os_log_with_type(s_diagLog, OS_LOG_TYPE_DEFAULT, "%{public}s", buf);
#endif
    if (g_verboseOn) {
        fprintf(stderr, "[garnet-metal] %s\n", buf);
    }
}

GARNET_INTERNAL NSError *rdna4_err(NSInteger code, NSString *msg) {
    return [NSError errorWithDomain:@"org.garnet.metal"
                               code:code
                           userInfo:@{ NSLocalizedDescriptionKey: msg ?: @"GarnetMetal error" }];
}

GARNET_INTERNAL void rdna4_add_protocols(Class cls, const char * const *names, size_t count, const char *tag) {
    (void)tag;
    if (!cls || !names) return;
    for (size_t i = 0; i < count; ++i) {
        if (!names[i]) continue;
        Protocol *p = objc_getProtocol(names[i]);
        if (p) {
            class_addProtocol(cls, p);
            gm_census_check_class(cls, p);
        }
    }
}

GARNET_INTERNAL NSString *rdna4_sha256hex(NSData *data) {
    char hex[65];
    gm_sha256_hex(data ? data.bytes : "", data ? data.length : 0u, hex);
    return [NSString stringWithUTF8String:hex];
}

GARNET_INTERNAL BOOL rdna4_number_u64(CFTypeRef value, uint64_t *out) {
    if (!value || !out) return NO;
    id obj = (__bridge id)value;
    if (![obj isKindOfClass:[NSNumber class]]) return NO;
    NSNumber *num = (NSNumber *)obj;
    long long sv = [num longLongValue];
    if (sv < 0) return NO;
    *out = [num unsignedLongLongValue];
    return YES;
}

GARNET_INTERNAL PFN_vkVoidFunction rdna4_gipa(VkInstance inst, const char *name) {
    if (!name) return NULL;
    VkInstance useInst = (inst != VK_NULL_HANDLE) ? inst : RDNA4R.inst;
    if (RDNA4R.coreDev.vk.get_instance_proc_addr && useInst != VK_NULL_HANDLE) {
        PFN_vkVoidFunction p = RDNA4R.coreDev.vk.get_instance_proc_addr(useInst, name);
        if (p) return p;
    }
    return g_radvHandle ? (PFN_vkVoidFunction)dlsym(g_radvHandle, name) : NULL;
}

GARNET_INTERNAL void rdna4_qlock(void) { gm_mutex_lock(&RDNA4R.coreDev.queue_mu); }
GARNET_INTERNAL void rdna4_qunlock(void) { gm_mutex_unlock(&RDNA4R.coreDev.queue_mu); }
GARNET_INTERNAL void rdna4_compute_qlock(void) { gm_mutex_lock(&RDNA4R.coreDev.compute_q_mu); }
GARNET_INTERNAL void rdna4_compute_qunlock(void) { gm_mutex_unlock(&RDNA4R.coreDev.compute_q_mu); }

GARNET_INTERNAL void rdna4_quarantine(id obj, VkResult fault) {
    static NSMutableArray *g_quarantined = nil;
    static pthread_mutex_t g_qMu = PTHREAD_MUTEX_INITIALIZER;
    if (obj) {
        pthread_mutex_lock(&g_qMu);
        if (!g_quarantined) g_quarantined = [NSMutableArray array];
        [g_quarantined addObject:obj];
        pthread_mutex_unlock(&g_qMu);
    }
    gm_vk_quarantine(&RDNA4R.coreDev, fault);
    atomic_store_explicit(&rdna4_submit_fault, (int)fault, memory_order_release);
}

/* Objects handed to rdna4_quarantine() stay retained after a recovery: only new work resumes. */
GARNET_INTERNAL void rdna4_schedule_recovery(void) {
    static _Atomic bool scheduled = false;
    if (atomic_exchange(&scheduled, true)) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        /* Without the status page the state of the kernel is unknown: stay quarantined. */
        const bool healthy = RDNA4R.ok && RDNA4R.seqnoPage.attached &&
                             !gm_seqno_page_is_faulted(&RDNA4R.seqnoPage, NULL, NULL);
        if (gm_vk_try_recover(&RDNA4R.coreDev, healthy, rdna4_now(), UINT64_C(100000000))) {
            int lost = (int)VK_ERROR_DEVICE_LOST;
            (void)atomic_compare_exchange_strong(&rdna4_submit_fault, &lost, (int)VK_SUCCESS);
            const VkResult again = gm_vk_fault_code(&RDNA4R.coreDev);
            if (again != VK_SUCCESS) atomic_store(&rdna4_submit_fault, (int)again);
            else RDNA4LOG("device recovered: all queues drained after the quarantine");
        }
        atomic_store(&scheduled, false);
    });
}

GARNET_INTERNAL int rdna4_find_mem(uint32_t bits, VkMemoryPropertyFlags req) {
    return gm_vk_find_mem_type(&RDNA4R.mp, bits, req, 0u, 0u);
}

GARNET_INTERNAL BOOL rdna4_requirements2(VkBuffer buf, VkImage img,
                                         VkMemoryRequirements *mrOut,
                                         BOOL *prefersDed, BOOL *requiresDed,
                                         BOOL requireDedicatedQuery) {
    if (!mrOut) return NO;
    memset(mrOut, 0, sizeof(*mrOut));
    if (prefersDed) *prefersDed = NO;
    if (requiresDed) *requiresDed = NO;
    if (!RDNA4R.ok) return NO;

    VkMemoryDedicatedRequirements ded = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
    };
    VkMemoryRequirements2 mr2 = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
        .pNext = &ded,
    };
    if (img != VK_NULL_HANDLE) {
        if (RDNA4R.coreDev.vk.get_image_memory_requirements2) {
            VkImageMemoryRequirementsInfo2 info = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
                .image = img,
            };
            RDNA4R.coreDev.vk.get_image_memory_requirements2(RDNA4R.dev, &info, &mr2);
            *mrOut = mr2.memoryRequirements;
            if (prefersDed) *prefersDed = (ded.prefersDedicatedAllocation != VK_FALSE);
            if (requiresDed) *requiresDed = (ded.requiresDedicatedAllocation != VK_FALSE);
            return YES;
        }
        if (!requireDedicatedQuery && RDNA4R.coreDev.vk.get_image_memory_requirements) {
            RDNA4R.coreDev.vk.get_image_memory_requirements(RDNA4R.dev, img, mrOut);
            return YES;
        }
        return NO;
    }
    if (buf != VK_NULL_HANDLE) {
        if (RDNA4R.coreDev.vk.get_buffer_memory_requirements2) {
            VkBufferMemoryRequirementsInfo2 info = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,
                .buffer = buf,
            };
            RDNA4R.coreDev.vk.get_buffer_memory_requirements2(RDNA4R.dev, &info, &mr2);
            *mrOut = mr2.memoryRequirements;
            if (prefersDed) *prefersDed = (ded.prefersDedicatedAllocation != VK_FALSE);
            if (requiresDed) *requiresDed = (ded.requiresDedicatedAllocation != VK_FALSE);
            return YES;
        }
        if (!requireDedicatedQuery && RDNA4R.coreDev.vk.get_buffer_memory_requirements) {
            RDNA4R.coreDev.vk.get_buffer_memory_requirements(RDNA4R.dev, buf, mrOut);
            return YES;
        }
        return NO;
    }
    return NO;
}

GARNET_INTERNAL VkDeviceAddress rdna4_vkGetBufferAddress(VkDevice dev,
                                                         const VkBufferDeviceAddressInfo *info) {
    if (!RDNA4R.ok || !info || info->buffer == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.get_buffer_device_address)
        return 0ull;
    VkDevice useDev = (dev != VK_NULL_HANDLE) ? dev : RDNA4R.dev;
    return RDNA4R.coreDev.vk.get_buffer_device_address(useDev, info);
}

GARNET_INTERNAL VkResult rdna4_drain_queue_bounded(VkQueue q, int queueKind, uint64_t budgetNs) {
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE || q == VK_NULL_HANDLE ||
        gm_vk_is_quarantined(&RDNA4R.coreDev)) {
        return VK_ERROR_DEVICE_LOST;
    }
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->queue_submit || !vk->wait_for_fences) return VK_ERROR_INITIALIZATION_FAILED;

    VkFence fence = VK_NULL_HANDLE;
    VkResult sr = rdna4_fence_take(&fence);
    if (sr != VK_SUCCESS) return sr;

    if (queueKind == 1) rdna4_compute_qlock();
    else if (queueKind == 2) gm_mutex_lock(&RDNA4R.coreDev.transfer_q_mu);
    else rdna4_qlock();
    sr = vk->queue_submit(q, 0u, NULL, fence);
    if (queueKind == 1) rdna4_compute_qunlock();
    else if (queueKind == 2) gm_mutex_unlock(&RDNA4R.coreDev.transfer_q_mu);
    else rdna4_qunlock();

    if (sr != VK_SUCCESS) {
        rdna4_fence_give(fence);
        if (sr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(nil, sr);
        return sr;
    }

    VkResult wr = vk->wait_for_fences(RDNA4R.dev, 1u, &fence, VK_TRUE, budgetNs);
    if (wr == VK_SUCCESS) {
        rdna4_fence_give(fence);
        return VK_SUCCESS;
    }
    if (wr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(nil, wr);
    /* Keep unresolved fence leaked so RADV never signals a recycled/destroyed fence. */
    return wr;
}

GARNET_INTERNAL BOOL rdna4_oneshot(NSError **err, void (^block)(VkCommandBuffer cmd), BOOL *unresolved) {
    if (unresolved) *unresolved = NO;
    if (!block || !RDNA4R.ok || gm_vk_is_quarantined(&RDNA4R.coreDev)) {
        if (err) *err = rdna4_err(11, @"RADV device unavailable for one-shot submission");
        return NO;
    }
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->allocate_command_buffers || !vk->begin_command_buffer ||
        !vk->end_command_buffer || !vk->queue_submit || !vk->create_fence ||
        !vk->wait_for_fences) {
        if (err) *err = rdna4_err(11, @"RADV command dispatch unavailable");
        return NO;
    }

    pthread_mutex_lock(&g_oneshotMu);
    if (g_oneshotPool == VK_NULL_HANDLE && vk->create_command_pool) {
        VkCommandPoolCreateInfo pci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = RDNA4R.qfi,
        };
        if (vk->create_command_pool(RDNA4R.dev, &pci, NULL, &g_oneshotPool) != VK_SUCCESS) {
            pthread_mutex_unlock(&g_oneshotMu);
            if (err) *err = rdna4_err(11, @"vkCreateCommandPool(oneshot) failed");
            return NO;
        }
    }
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = g_oneshotPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1u,
    };
    if (vk->allocate_command_buffers(RDNA4R.dev, &ai, &cmd) != VK_SUCCESS) {
        pthread_mutex_unlock(&g_oneshotMu);
        if (err) *err = rdna4_err(11, @"vkAllocateCommandBuffers(oneshot) failed");
        return NO;
    }
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vk->begin_command_buffer(cmd, &bi) != VK_SUCCESS) {
        vk->free_command_buffers(RDNA4R.dev, g_oneshotPool, 1u, &cmd);
        pthread_mutex_unlock(&g_oneshotMu);
        if (err) *err = rdna4_err(11, @"vkBeginCommandBuffer(oneshot) failed");
        return NO;
    }

    block(cmd);

    VkResult er = vk->end_command_buffer(cmd);
    VkFence fence = VK_NULL_HANDLE;
    VkResult sr = (er == VK_SUCCESS) ? rdna4_fence_take(&fence) : er;
    BOOL keepLeaked = NO;
    if (sr == VK_SUCCESS) {
        const uint64_t drainDeadlineNs =
            rdna4_now() + gm_azero_drain_budget_ns(rdna4_is_ws() ? true : false);
        /* Drain in-flight async compute work with a bounded fence wait before one-shot GFX copies
         * so host transfers observe prior MEC writes without unbounded queue_wait_idle stalls. */
        if (RDNA4R.asyncComputeOn && RDNA4R.coreDev.compute_q != VK_NULL_HANDLE) {
            const uint64_t compBudgetNs = gm_deadline_remaining_ns(rdna4_now(), drainDeadlineNs);
            VkResult dr = rdna4_drain_queue_bounded(RDNA4R.coreDev.compute_q, 1, compBudgetNs);
            if (dr != VK_SUCCESS) {
                sr = dr;
                if (unresolved) *unresolved = YES;
            }
        }
        if (sr == VK_SUCCESS) {
            VkSubmitInfo si = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .commandBufferCount = 1u,
                .pCommandBuffers = &cmd,
            };
            rdna4_qlock();
            if (RDNA4R.coreDev.bar.full_bar || RDNA4R.coreDev.bar.shared_vram_mode != GM_SHARED_VRAM_FORCE_OFF)
                gm_wc_sfence();
            sr = vk->queue_submit(RDNA4R.q, 1u, &si, fence);
            rdna4_qunlock();
            if (sr == VK_SUCCESS) {
                const uint64_t waitBudgetNs = gm_deadline_remaining_ns(rdna4_now(), drainDeadlineNs);
                sr = vk->wait_for_fences(RDNA4R.dev, 1u, &fence, VK_TRUE, waitBudgetNs);
                if (sr != VK_SUCCESS) {
                    keepLeaked = YES;
                    if (unresolved) *unresolved = YES;
                }
            }
        }
        if (!keepLeaked) rdna4_fence_give(fence);
    }
    if (!keepLeaked) vk->free_command_buffers(RDNA4R.dev, g_oneshotPool, 1u, &cmd);
    pthread_mutex_unlock(&g_oneshotMu);

    if (sr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(nil, sr);
    if (sr != VK_SUCCESS && err) {
        *err = rdna4_err(11, [NSString stringWithFormat:@"one-shot GPU submit/wait failed (%d)", sr]);
    }
    return sr == VK_SUCCESS;
}

GARNET_INTERNAL void rdna4_full_barrier(VkCommandBuffer cmd) {
    if (cmd == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0u,
                                           1u, &mb, 0u, NULL, 0u, NULL);
}

GARNET_INTERNAL void rdna4_full_barrier_for_queue(VkCommandBuffer cmd, BOOL isComputeQueue) {
    if (!isComputeQueue) {
        rdna4_full_barrier(cmd);
        return;
    }
    if (cmd == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                         VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                         VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT |
                         VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT,
    };
    const VkPipelineStageFlags st =
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
        VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_HOST_BIT;
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, st, st, 0u, 1u, &mb, 0u, NULL, 0u, NULL);
}

GARNET_INTERNAL void rdna4_host_visibility_barrier(VkCommandBuffer cmd) {
    if (cmd == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT,
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                           VK_PIPELINE_STAGE_HOST_BIT, 0u,
                                           1u, &mb, 0u, NULL, 0u, NULL);
}

GARNET_INTERNAL void rdna4_pc_save(const char *reason) {
    (void)reason;
    if (!RDNA4R.ok || !RDNA4R.cachePlan.disk_writes_allowed || !RDNA4R.cachePlan.pipecache_path[0])
        return;
    (void)gm_pipecache_flush_sync(&RDNA4R.coreDev);
    gm_pc_refresh_cached_blob_size();
    g_lastPcSaveNs = rdna4_now();
}

GARNET_INTERNAL void rdna4_pc_maybe_save_after_compile(uint64_t elapsedNs, const char *reason) {
    (void)reason;
    if (!RDNA4R.ok || !RDNA4R.cachePlan.disk_writes_allowed) return;
    /* Use cached atomic blob size updated on background/sync flush instead of calling
     * vkGetPipelineCacheData(..., NULL) synchronously on every shader compile. */
    const size_t blobSz = atomic_load_explicit(&g_cachedPcBlobSz, memory_order_relaxed);
    uint64_t debounceNs = gm_pipecache_save_debounce_ns(blobSz);
    uint64_t now = rdna4_now();
    if (elapsedNs >= GM_PIPECACHE_SLOW_NS || (now - g_lastPcSaveNs) >= debounceNs) {
        gm_pipecache_note_compile(&RDNA4R.coreDev, elapsedNs);
        g_lastPcSaveNs = now;
    }
}

static void gm_atexit_flush_pipecache(void) {
    rdna4_pretranslate_shutdown_all();
    if (RDNA4R.ok && RDNA4R.cachePlan.disk_writes_allowed) {
        (void)gm_pipecache_flush_sync(&RDNA4R.coreDev);
    }
}

GARNET_INTERNAL void rdna4_note_gfx_or_rt_encoded(void) {}

static enum rdna4dc_matrix_type gm_matrix_type(VkComponentTypeKHR type) {
    switch (type) {
    case VK_COMPONENT_TYPE_FLOAT16_KHR: return RDNA4DC_MATRIX_F16;
    case VK_COMPONENT_TYPE_FLOAT32_KHR: return RDNA4DC_MATRIX_F32;
    case VK_COMPONENT_TYPE_BFLOAT16_KHR: return RDNA4DC_MATRIX_BF16;
    case VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT: return RDNA4DC_MATRIX_E4M3;
    case VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT: return RDNA4DC_MATRIX_E5M2;
    case VK_COMPONENT_TYPE_SINT8_KHR: return RDNA4DC_MATRIX_I8;
    case VK_COMPONENT_TYPE_UINT8_KHR: return RDNA4DC_MATRIX_U8;
    case VK_COMPONENT_TYPE_SINT32_KHR: return RDNA4DC_MATRIX_I32;
    case VK_COMPONENT_TYPE_UINT32_KHR: return RDNA4DC_MATRIX_U32;
    default: return 0;
    }
}

static unsigned gm_fsr3_search_wave(unsigned minSize, unsigned maxSize, unsigned maxGroups,
                                    int computeStage, int sizeControl, int fullSubgroups) {
    if (!minSize || !computeStage || !sizeControl || !fullSubgroups) return 0u;
    if (minSize <= 32u && maxSize >= 32u && maxGroups >= 2u) return 32u;
    if (minSize <= 64u && maxSize >= 64u && maxGroups >= 1u) return 64u;
    return 0u;
}

static rdna4dc_matrix_caps gm_probe_matrix_caps(const gm_vk_device_t *d) {
    if (!d || !d->ok || d->is_ws || !d->feats.cooperative_matrix)
        return (rdna4dc_matrix_caps){ 0 };
    rdna4dc_matrix_probe probe = {
        .extension = 1,
        .feature = 1,
        .compute_stage = (d->coop_matrix_stages & VK_SHADER_STAGE_COMPUTE_BIT) != 0,
        .memory_model = d->feats.vulkan_memory_model ? 1 : 0,
        .float16 = d->feats.shader_float16 ? 1 : 0,
        .int8 = d->feats.shader_int8 ? 1 : 0,
        .float8_extension = d->feats.shader_float8 ? 1 : 0,
        .float8_type = d->feats.shader_float8 ? 1 : 0,
        .float8_matrix = d->feats.shader_float8 ? 1 : 0,
        .bfloat16_extension = d->feats.shader_bfloat16 ? 1 : 0,
        .bfloat16_type = d->feats.shader_bfloat16 ? 1 : 0,
        .bfloat16_matrix = d->feats.shader_bfloat16 ? 1 : 0,
    };
    if (!rdna4dc_matrix_queryable(&probe)) return (rdna4dc_matrix_caps){ 0 };
    PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR getProps = d->vk.get_pd_coop_matrix_props;
    if (!getProps && d->inst != VK_NULL_HANDLE) {
        getProps = (PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR)
            rdna4_gipa(d->inst, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
    }
    uint32_t count = 0u;
    if (!getProps || getProps(d->pd, &count, NULL) != VK_SUCCESS ||
        count == 0u || count > RDNA4DC_MATRIX_MAX_ROWS) {
        return (rdna4dc_matrix_caps){ 0 };
    }
    const uint32_t capacity = count;
    VkCooperativeMatrixPropertiesKHR props[RDNA4DC_MATRIX_MAX_ROWS];
    memset(props, 0, sizeof(props));
    for (uint32_t i = 0u; i < capacity; ++i)
        props[i].sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
    if (getProps(d->pd, &count, props) != VK_SUCCESS || count > capacity)
        return (rdna4dc_matrix_caps){ 0 };

    rdna4dc_matrix_row rows[RDNA4DC_MATRIX_MAX_ROWS];
    for (uint32_t i = 0u; i < count; ++i) {
        const VkCooperativeMatrixPropertiesKHR *p = &props[i];
        rows[i] = (rdna4dc_matrix_row){
            p->MSize, p->NSize, p->KSize, p->scope == VK_SCOPE_SUBGROUP_KHR,
            gm_matrix_type(p->AType), gm_matrix_type(p->BType),
            gm_matrix_type(p->CType), gm_matrix_type(p->ResultType),
            p->saturatingAccumulation != VK_FALSE,
        };
    }
    probe.query_complete = 1;
    probe.rows = rows;
    probe.count = count;
    return rdna4dc_matrix_from_probe(&probe);
}

static rdna4dc_metal3_probe gm_build_metal3_probe(void) {
    const gm_vk_device_t *d = &RDNA4R.coreDev;
    const gm_vk_features_t *f = &d->feats;
    const VkPhysicalDeviceProperties *pp = &d->props;
    const BOOL hasWriteTs = (d->vk.cmd_write_timestamp2 != NULL || d->vk.cmd_write_timestamp != NULL);
    const BOOL hasBindSparse = (d->vk.queue_bind_sparse != NULL);
    return (rdna4dc_metal3_probe){
        .api_1_2 = (d->vk_api_version >= VK_API_VERSION_1_2) ? 1 : 0,
        .shader_int64 = f->shader_int64 ? 1 : 0,
        .buffer_device_address = f->buffer_device_address ? 1 : 0,
        .sample_rate_shading = f->sample_rate_shading ? 1 : 0,
        .ext_barycentric = f->fragment_shader_barycentric ? 1 : 0,
        .feat_barycentric = f->fragment_shader_barycentric ? 1 : 0,
        .ext_atomic_float = f->atomic_float ? 1 : 0,
        .feat_atomic_float_buffer = f->atomic_float_buffer ? 1 : 0,
        .feat_atomic_float_buffer_add = f->atomic_float_buffer_add ? 1 : 0,
        .feat_atomic_float_shared = f->atomic_float_shared ? 1 : 0,
        .feat_atomic_float_shared_add = f->atomic_float_shared_add ? 1 : 0,
        .feat_atomic_float_image = f->atomic_float_image ? 1 : 0,
        .feat_atomic_float_image_add = f->atomic_float_image_add ? 1 : 0,
        .ext_atomic_float2 = f->atomic_float2 ? 1 : 0,
        .feat_atomic_float_buffer_minmax = f->atomic_float_buffer_minmax ? 1 : 0,
        .feat_atomic_float_shared_minmax = f->atomic_float_shared_minmax ? 1 : 0,
        .ext_atomic_int64 = (d->vk_api_version >= VK_API_VERSION_1_2 || f->has_atomic_int64_ext) ? 1 : 0,
        .feat_atomic_int64_buffer = f->atomic_int64_buffer ? 1 : 0,
        .feat_atomic_int64_shared = f->atomic_int64_shared ? 1 : 0,
        .ext_mesh_shader = f->mesh_shader ? 1 : 0,
        .feat_task_shader = f->task_shader ? 1 : 0,
        .feat_mesh_shader = f->mesh_shader ? 1 : 0,
        .mesh_max_payload_bytes = d->mesh_props.maxTaskPayloadSize,
        .object_max_workgroup_count = {
            d->mesh_props.maxTaskWorkGroupCount[0],
            d->mesh_props.maxTaskWorkGroupCount[1],
            d->mesh_props.maxTaskWorkGroupCount[2],
        },
        .object_max_workgroup_total_count = d->mesh_props.maxTaskWorkGroupTotalCount,
        .object_max_workgroup_invocations = d->mesh_props.maxTaskWorkGroupInvocations,
        .mesh_max_workgroup_count = {
            d->mesh_props.maxMeshWorkGroupCount[0],
            d->mesh_props.maxMeshWorkGroupCount[1],
            d->mesh_props.maxMeshWorkGroupCount[2],
        },
        .mesh_max_workgroup_total_count = d->mesh_props.maxMeshWorkGroupTotalCount,
        .mesh_max_workgroup_invocations = d->mesh_props.maxMeshWorkGroupInvocations,
        .mesh_max_output_vertices = d->mesh_props.maxMeshOutputVertices,
        .mesh_max_output_primitives = d->mesh_props.maxMeshOutputPrimitives,
        .ext_deferred_host_ops = f->deferred_host_ops ? 1 : 0,
        .ext_accel_struct = f->accel_struct ? 1 : 0,
        .feat_accel_struct = f->accel_struct ? 1 : 0,
        .feat_accel_indirect_build = f->accel_indirect_build ? 1 : 0,
        .feat_accel_uab = f->accel_uab ? 1 : 0,
        .rt_min_scratch_alignment = d->accel_props.minAccelerationStructureScratchOffsetAlignment,
        .rt_max_geometries = d->accel_props.maxGeometryCount,
        .rt_max_instances = d->accel_props.maxInstanceCount,
        .rt_max_primitives = d->accel_props.maxPrimitiveCount,
        .ext_ray_query = f->ray_query ? 1 : 0,
        .feat_ray_query = f->ray_query ? 1 : 0,
        .ext_ray_tracing_position_fetch = f->ray_tracing_position_fetch ? 1 : 0,
        .feat_ray_tracing_position_fetch = f->ray_tracing_position_fetch ? 1 : 0,
        .timestamp_query_funcs = (RDNA4R.occOK && hasWriteTs) ? 1 : 0,
        .timestamp_compute_and_graphics = pp->limits.timestampComputeAndGraphics != VK_FALSE,
        .timestamp_period_ns = pp->limits.timestampPeriod,
        .timestamp_valid_bits = d->gfx_timestamp_valid_bits,
        .sparse_queue = d->gfx_sparse_queue ? 1 : 0,
        .sparse_bind_func = hasBindSparse ? 1 : 0,
        .sparse_binding = f->sparse_binding ? 1 : 0,
        .sparse_residency_buffer = f->sparse_residency_buffer ? 1 : 0,
        .sparse_residency_image_2d = f->sparse_residency_image_2d ? 1 : 0,
        .sparse_residency_image_3d = f->sparse_residency_image_3d ? 1 : 0,
        .sparse_residency_2_samples = f->sparse_residency_2_samples ? 1 : 0,
        .sparse_residency_4_samples = f->sparse_residency_4_samples ? 1 : 0,
        .sparse_residency_8_samples = f->sparse_residency_8_samples ? 1 : 0,
        .sparse_residency_16_samples = f->sparse_residency_16_samples ? 1 : 0,
        .sparse_residency_aliased = f->sparse_residency_aliased ? 1 : 0,
        .matrix = &g_matrixCaps,
    };
}

GARNET_INTERNAL rdna4dc_caps rdna4_device_caps(void) {
    if (!RDNA4R.ok) return rdna4dc_fallback();

    const VkPhysicalDeviceProperties *props = &RDNA4R.coreDev.props;
    const VkPhysicalDeviceMemoryProperties *mp = &RDNA4R.coreDev.mem_props;
    rdna4dc_heap heaps[VK_MAX_MEMORY_HEAPS];
    size_t nheaps = 0u;
    uint64_t totalLocal = 0ull;
    for (uint32_t i = 0u; i < mp->memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i) {
        int isLocal = (mp->memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? 1 : 0;
        heaps[nheaps++] = (rdna4dc_heap){ .size = (uint64_t)mp->memoryHeaps[i].size, .device_local = isLocal };
        if (isLocal) totalLocal += (uint64_t)mp->memoryHeaps[i].size;
    }
    uint64_t vramBytes = RDNA4R.coreDev.bar.vram_bytes ? RDNA4R.coreDev.bar.vram_bytes : totalLocal;
    if (nheaps == 0u && vramBytes > 0ull) {
        heaps[nheaps++] = (rdna4dc_heap){ .size = vramBytes, .device_local = 1 };
    }
    /* Non-WindowServer apps follow kernel QueryInfo BUDGET_CAP (capped at 75% VRAM fallback)
     * across Full-BAR and Small-BAR GPUs; WindowServer keeps the full VRAM budget. */
    const uint64_t budgetBytes = gm_gate_effective_vram_budget(
        rdna4_is_ws() ? true : false, vramBytes, &RDNA4R.grntProbe);
    const rdna4dc_metal3_probe m3probe = gm_build_metal3_probe();
    rdna4dc_properties p = {
        .name = props->deviceName[0] ? props->deviceName : "AMD Radeon (native Vulkan)",
        .heaps = heaps,
        .heap_count = nheaps,
        .storage_buffer_range = props->limits.maxStorageBufferRange ? (uint64_t)props->limits.maxStorageBufferRange : (UINT64_C(2) << 30),
        .allocation_size = budgetBytes,
        .logical_buffer_size = budgetBytes,
        .allocation_budget = budgetBytes,
        .budget_valid = budgetBytes > 0ull ? 1 : 0,
        .addressing64 = (RDNA4R.bufferAddress && RDNA4R.shaderInt64) ? 1 : 0,
        .workgroup_size = {
            props->limits.maxComputeWorkGroupSize[0] ? props->limits.maxComputeWorkGroupSize[0] : 1024u,
            props->limits.maxComputeWorkGroupSize[1] ? props->limits.maxComputeWorkGroupSize[1] : 1024u,
            props->limits.maxComputeWorkGroupSize[2] ? props->limits.maxComputeWorkGroupSize[2] : 64u,
        },
        .invocations = props->limits.maxComputeWorkGroupInvocations ? props->limits.maxComputeWorkGroupInvocations : 1024u,
        .shared_memory = props->limits.maxComputeSharedMemorySize ? props->limits.maxComputeSharedMemorySize : 32768u,
        .subgroup_size = RDNA4R.subgroupSize ? RDNA4R.subgroupSize : 32u,
        .metal3 = &m3probe,
    };
    rdna4dc_caps c = rdna4dc_from_properties(&p);
    /* Ensure 64-bit BDA devices expose full app/WS budget (not clamped to 128 MiB),
     * while strictly bounding non-WS processes to 75% appBudget. */
    if (budgetBytes > 0ull) {
        if (c.working_set < budgetBytes || c.working_set > budgetBytes) c.working_set = budgetBytes;
        if (c.allocation_budget < budgetBytes || c.allocation_budget > budgetBytes) c.allocation_budget = budgetBytes;
    }
    if (RDNA4R.bufferAddress && budgetBytes > 0ull) {
        c.buffer_length = budgetBytes;
    }
    return c;
}

GARNET_INTERNAL rdna4dc_metal3_caps rdna4_metal3_caps(void) {
    if (!RDNA4R.ok) return rdna4dc_metal3_fallback();
    const rdna4dc_metal3_probe m3probe = gm_build_metal3_probe();
    return rdna4dc_metal3_from_probe(&m3probe);
}

static void *gm_open_radv_dylib(void) {
    const char *envPath = getenv("GARNET_RADV_PATH");
    if (envPath && envPath[0]) {
        void *h = dlopen(envPath, RTLD_NOW | RTLD_LOCAL);
        if (h) return h;
    }
    NSBundle *b = [NSBundle bundleForClass:GarnetDevice.class];
    if (b.resourcePath.length) {
        NSString *p = [b.resourcePath stringByAppendingPathComponent:@"libvulkan_radeon.dylib"];
        void *h = dlopen(p.UTF8String, RTLD_NOW | RTLD_LOCAL);
        if (h) return h;
    }
    if (b.privateFrameworksPath.length) {
        NSString *p = [b.privateFrameworksPath stringByAppendingPathComponent:@"libvulkan_radeon.dylib"];
        void *h = dlopen(p.UTF8String, RTLD_NOW | RTLD_LOCAL);
        if (h) return h;
    }
    return dlopen("libvulkan_radeon.dylib", RTLD_NOW | RTLD_LOCAL);
}

#define GM_LOAD_SYM(handle, field, sym) do { \
    vk->field = (__typeof__(vk->field))dlsym((handle), (sym)); \
} while (0)

static BOOL gm_populate_radv_dispatch_preopen(void *h, gm_vk_dispatch_t *vk) {
    memset(vk, 0, sizeof(*vk));
    if (!h) return NO;
    /* Prefer the private non-delegating RADV entry point so a denylisted app
     * running MoltenVK -> Metal -> GarnetMetal -> RADV can never recurse. */
    GM_LOAD_SYM(h, get_instance_proc_addr, "radv_darwin_internal_get_instance_proc_addr");
    if (!vk->get_instance_proc_addr) {
        GM_LOAD_SYM(h, get_instance_proc_addr, "vk_icdGetInstanceProcAddr");
    }
    if (!vk->get_instance_proc_addr) {
        GM_LOAD_SYM(h, get_instance_proc_addr, "vkGetInstanceProcAddr");
    }
    if (!vk->get_instance_proc_addr) return NO;

    /* Stage 1 (pre-instance): per Vulkan ICD spec, GIPA(NULL, ...) only resolves global
     * entry points (vkCreateInstance). Instance/PD procs (Stage 2) and device/queue/cmd
     * procs (Stage 3) are resolved inside gm_vk_device_open() after vkCreateInstance and
     * vkCreateDevice succeed. */
    void *ci = (void *)vk->get_instance_proc_addr(VK_NULL_HANDLE, "vkCreateInstance");
    if (!ci) ci = dlsym(h, "vkCreateInstance");
    vk->create_instance = (PFN_vkCreateInstance)ci;
    GM_LOAD_SYM(h, radv_set_service_class, "radv_darwin_set_service_class");
    GM_LOAD_SYM(h, radv_export_compute_pm4_v1, "radv_darwin_export_compute_pm4_v1");
    GM_LOAD_SYM(h, radv_export_timeline_syncobj_v1, "radv_darwin_export_timeline_syncobj_v1");
    GM_LOAD_SYM(h, radv_import_timeline_syncobj_v1, "radv_darwin_import_timeline_syncobj_v1");
    GM_LOAD_SYM(h, radv_submit_compute_pm4_v1, "radv_darwin_submit_compute_pm4_v1");
    GM_LOAD_SYM(h, radv_wait_seqno_v1, "radv_darwin_wait_seqno_v1");
    GM_LOAD_SYM(h, radv_cmd_begin_dispatch_overflow_v1, "radv_darwin_cmd_begin_dispatch_overflow_v1");
    GM_LOAD_SYM(h, radv_cmd_end_dispatch_overflow_v1, "radv_darwin_cmd_end_dispatch_overflow_v1");
    RDNA4R.radvRdna4nCall = (rdna4_darwin_rdna4n_call_fn)dlsym(h, "radv_darwin_rdna4n_call");
    RDNA4R.radvImportVramBo = (rdna4_darwin_import_vram_bo_fn)dlsym(h, "radv_darwin_import_vram_bo");
    RDNA4R.radvImportVramBoV2 = (rdna4_darwin_import_vram_bo_v2_fn)dlsym(h, "radv_darwin_import_vram_bo_v2");
#ifdef __APPLE__
    g_radvGetConn = (gm_radv_get_conn_fn)dlsym(h, "radv_darwin_rdna4n_get_conn");
#endif
    return vk->create_instance != NULL;
}

static void gm_resolve_device_ext_procs(gm_vk_device_t *d) {
    if (!d || d->dev == VK_NULL_HANDLE || !d->vk.get_device_proc_addr) return;
    PFN_vkGetDeviceProcAddr gdpa = d->vk.get_device_proc_addr;
    VkDevice dev = d->dev;

#define GM_GDPA_FIELD(dst, sym) do { \
    void *fn_ = (void *)gdpa(dev, (sym)); \
    if (fn_) (dst) = (__typeof__(dst))fn_; \
} while (0)
    GM_GDPA_FIELD(d->vk.cmd_push_descriptor_set, "vkCmdPushDescriptorSetKHR");
    GM_GDPA_FIELD(d->vk.get_mem_host_ptr_props, "vkGetMemoryHostPointerPropertiesEXT");
    GM_GDPA_FIELD(d->vk.copy_memory_to_image, "vkCopyMemoryToImageEXT");
    GM_GDPA_FIELD(d->vk.copy_image_to_memory, "vkCopyImageToMemoryEXT");
    GM_GDPA_FIELD(d->vk.transition_image_layout, "vkTransitionImageLayoutEXT");

    GM_GDPA_FIELD(RDNA4R.cmdPushDescSet, "vkCmdPushDescriptorSetKHR");
    GM_GDPA_FIELD(RDNA4R.cmdPipelineBarrier2, "vkCmdPipelineBarrier2");
    if (!RDNA4R.cmdPipelineBarrier2) GM_GDPA_FIELD(RDNA4R.cmdPipelineBarrier2, "vkCmdPipelineBarrier2KHR");
    GM_GDPA_FIELD(RDNA4R.cmdSetCullMode, "vkCmdSetCullMode");
    if (!RDNA4R.cmdSetCullMode) GM_GDPA_FIELD(RDNA4R.cmdSetCullMode, "vkCmdSetCullModeEXT");
    GM_GDPA_FIELD(RDNA4R.cmdSetFrontFace, "vkCmdSetFrontFace");
    if (!RDNA4R.cmdSetFrontFace) GM_GDPA_FIELD(RDNA4R.cmdSetFrontFace, "vkCmdSetFrontFaceEXT");
    GM_GDPA_FIELD(RDNA4R.cmdSetPrimitiveTopology, "vkCmdSetPrimitiveTopology");
    if (!RDNA4R.cmdSetPrimitiveTopology) GM_GDPA_FIELD(RDNA4R.cmdSetPrimitiveTopology, "vkCmdSetPrimitiveTopologyEXT");
    GM_GDPA_FIELD(RDNA4R.cmdSetPrimitiveRestartEnable, "vkCmdSetPrimitiveRestartEnable");
    if (!RDNA4R.cmdSetPrimitiveRestartEnable) GM_GDPA_FIELD(RDNA4R.cmdSetPrimitiveRestartEnable, "vkCmdSetPrimitiveRestartEnableEXT");
    if (d->feats.eds3_polygon_mode) {
        GM_GDPA_FIELD(RDNA4R.cmdSetPolygonMode, "vkCmdSetPolygonModeEXT");
    } else {
        RDNA4R.cmdSetPolygonMode = NULL;
    }
    if (d->feats.eds3_depth_clamp_enable) {
        GM_GDPA_FIELD(RDNA4R.cmdSetDepthClampEnable, "vkCmdSetDepthClampEnableEXT");
    } else {
        RDNA4R.cmdSetDepthClampEnable = NULL;
    }
    RDNA4R.cmdSetDepthClipEnable =
        (d->feats.depth_clip_enable && d->feats.eds3_depth_clip_enable)
            ? d->vk.cmd_set_depth_clip_enable : NULL;
    if (d->feats.eds2_logic_op) {
        GM_GDPA_FIELD(RDNA4R.cmdSetLogicOp, "vkCmdSetLogicOpEXT");
        if (!RDNA4R.cmdSetLogicOp) GM_GDPA_FIELD(RDNA4R.cmdSetLogicOp, "vkCmdSetLogicOp");
    } else {
        RDNA4R.cmdSetLogicOp = NULL;
    }
    if (d->feats.eds3_logic_op_enable) {
        GM_GDPA_FIELD(RDNA4R.cmdSetLogicOpEnable, "vkCmdSetLogicOpEnableEXT");
    } else {
        RDNA4R.cmdSetLogicOpEnable = NULL;
    }
    if (d->feats.eds3_sample_mask) {
        GM_GDPA_FIELD(RDNA4R.cmdSetSampleMask, "vkCmdSetSampleMaskEXT");
    } else {
        RDNA4R.cmdSetSampleMask = NULL;
    }
    if (d->feats.eds3_provoking_vertex_mode) {
        GM_GDPA_FIELD(RDNA4R.cmdSetProvokingVertexMode, "vkCmdSetProvokingVertexModeEXT");
    } else {
        RDNA4R.cmdSetProvokingVertexMode = NULL;
    }
    GM_GDPA_FIELD(RDNA4R.cmdSetDepthTestEnable, "vkCmdSetDepthTestEnable");
    if (!RDNA4R.cmdSetDepthTestEnable) GM_GDPA_FIELD(RDNA4R.cmdSetDepthTestEnable, "vkCmdSetDepthTestEnableEXT");
    GM_GDPA_FIELD(rdna4_vkCmdSetDepthWriteEnable, "vkCmdSetDepthWriteEnable");
    if (!rdna4_vkCmdSetDepthWriteEnable) GM_GDPA_FIELD(rdna4_vkCmdSetDepthWriteEnable, "vkCmdSetDepthWriteEnableEXT");
    GM_GDPA_FIELD(rdna4_vkCmdSetDepthCompareOp, "vkCmdSetDepthCompareOp");
    if (!rdna4_vkCmdSetDepthCompareOp) GM_GDPA_FIELD(rdna4_vkCmdSetDepthCompareOp, "vkCmdSetDepthCompareOpEXT");
    GM_GDPA_FIELD(rdna4_vkCmdSetStencilTestEnable, "vkCmdSetStencilTestEnable");
    if (!rdna4_vkCmdSetStencilTestEnable) GM_GDPA_FIELD(rdna4_vkCmdSetStencilTestEnable, "vkCmdSetStencilTestEnableEXT");
    GM_GDPA_FIELD(RDNA4R.cmdSetStencilOp, "vkCmdSetStencilOp");
    if (!RDNA4R.cmdSetStencilOp) GM_GDPA_FIELD(RDNA4R.cmdSetStencilOp, "vkCmdSetStencilOpEXT");
    GM_GDPA_FIELD(RDNA4R.cmdTraceRays, "vkCmdTraceRaysKHR");
    GM_GDPA_FIELD(RDNA4R.createTracePipeline, "vkCreateRayTracingPipelinesKHR");
    GM_GDPA_FIELD(RDNA4R.traceGroupHandles, "vkGetRayTracingShaderGroupHandlesKHR");
    GM_GDPA_FIELD(RDNA4R.vkCmdExecuteGeneratedCommandsEXT, "vkCmdExecuteGeneratedCommandsEXT");
    GM_GDPA_FIELD(RDNA4R.vkCmdPreprocessGeneratedCommandsEXT, "vkCmdPreprocessGeneratedCommandsEXT");
    GM_GDPA_FIELD(RDNA4R.vkCreateIndirectCommandsLayoutEXT, "vkCreateIndirectCommandsLayoutEXT");
    GM_GDPA_FIELD(RDNA4R.vkCreateIndirectExecutionSetEXT, "vkCreateIndirectExecutionSetEXT");
    GM_GDPA_FIELD(RDNA4R.vkDestroyIndirectCommandsLayoutEXT, "vkDestroyIndirectCommandsLayoutEXT");
    GM_GDPA_FIELD(RDNA4R.vkDestroyIndirectExecutionSetEXT, "vkDestroyIndirectExecutionSetEXT");
    GM_GDPA_FIELD(RDNA4R.vkGetGeneratedCommandsMemoryRequirementsEXT, "vkGetGeneratedCommandsMemoryRequirementsEXT");
    GM_GDPA_FIELD(RDNA4R.vkUpdateIndirectExecutionSetPipelineEXT, "vkUpdateIndirectExecutionSetPipelineEXT");
    GM_GDPA_FIELD(rdna4_vkCmdSetSampleLocationsEXT, "vkCmdSetSampleLocationsEXT");
#undef GM_GDPA_FIELD

    /* Populate shared hidden Vulkan ICD function pointers for all ObjC TUs. */
    PFN_vkGetInstanceProcAddr gipa = d->vk.get_instance_proc_addr;
    VkInstance inst = d->inst;
#define GARNET_LOAD_VK_PROC(name) do { \
    void *fn_ = NULL; \
    if (strcmp(#name, "vkGetDeviceProcAddr") != 0 && \
        strncmp(#name, "vkGetPhysicalDevice", 19) != 0 && dev != VK_NULL_HANDLE) { \
        fn_ = (void *)gdpa(dev, #name); \
    } \
    if (!fn_ && gipa && inst != VK_NULL_HANDLE) fn_ = (void *)gipa(inst, #name); \
    if (!fn_ && gipa) fn_ = (void *)gipa(VK_NULL_HANDLE, #name); \
    if (!fn_ && g_radvHandle) fn_ = dlsym(g_radvHandle, #name); \
    name = (PFN_##name)fn_; \
} while (0);
    GARNET_VK_PROC_LIST(GARNET_LOAD_VK_PROC)
#undef GARNET_LOAD_VK_PROC
}

static void gm_sync_radv_facade_from_core(void) {
    gm_vk_device_t *d = &RDNA4R.coreDev;
    const gm_vk_features_t *f = &d->feats;
    RDNA4R.ok = d->ok ? YES : NO;
    RDNA4R.inst = d->inst;
    RDNA4R.pd = d->pd;
    RDNA4R.dev = d->dev;
    RDNA4R.q = d->gfx_q;
    RDNA4R.qfi = d->gfx_qfi;
    RDNA4R.computeQ = d->compute_q;
    RDNA4R.computeQfi = d->compute_qfi;
    RDNA4R.transferQ = d->transfer_q;
    RDNA4R.transferQfi = d->transfer_qfi;
    RDNA4R.pc = d->pc;
    RDNA4R.lim = d->props.limits;
    RDNA4R.mp = d->mem_props;
    RDNA4R.vkApiVersion = d->vk_api_version;
    RDNA4R.vulkan14Paths = d->vulkan14_paths;
    RDNA4R.asyncComputeOn = d->async_compute_on ? YES : NO;
    RDNA4R.asyncTransferOn = d->async_transfer_on ? YES : NO;
    RDNA4R.sdmaRingFlags = d->async_transfer_on ? GARNET_SDMA_RING_F_KERNEL_ASYNC : 0u;
    RDNA4R.bufferAddress = f->buffer_device_address ? YES : NO;
    RDNA4R.pushDescExt = f->push_descriptor ? YES : NO;
    RDNA4R.maxPushDesc = RDNA4R.pushDescExt ? 32u : 0u;
    if (d->vk.get_pd_properties2 && d->pd != VK_NULL_HANDLE) {
        VkPhysicalDevicePushDescriptorPropertiesKHR pdp = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR,
        };
        VkPhysicalDeviceVulkan12Properties v12p = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES,
            .pNext = &pdp,
        };
        VkPhysicalDeviceProperties2 p2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &v12p,
        };
        d->vk.get_pd_properties2(d->pd, &p2);
        RDNA4R.descriptorLimits = v12p;
        if (pdp.maxPushDescriptors > 0u) RDNA4R.maxPushDesc = pdp.maxPushDescriptors;
    }
    RDNA4R.maxPerSetDescriptors = d->max_per_set_descriptors;
    RDNA4R.maxViewports = d->props.limits.maxViewports
        ? (d->props.limits.maxViewports < 16u ? d->props.limits.maxViewports : 16u)
        : 1u;
    RDNA4R.fillModeNonSolid = f->fill_mode_non_solid ? YES : NO;
    RDNA4R.depthClamp = f->depth_clamp ? YES : NO;
    RDNA4R.depthClipEnable = f->depth_clip_enable ? YES : NO;
    RDNA4R.dualSrcBlend = f->dual_src_blend ? YES : NO;
    RDNA4R.multiDrawIndirect = f->multi_draw_indirect ? YES : NO;
    RDNA4R.indirectFirstInstance = f->indirect_first_instance ? YES : NO;
    RDNA4R.orderedColorAccess = f->ordered_color_access ? YES : NO;
    RDNA4R.fragInterlock = f->frag_interlock ? YES : NO;
    RDNA4R.pipelineCreationFeedback = (d->vk_api_version >= VK_API_VERSION_1_3) ? YES : NO;
    RDNA4R.sampleLocationCounts = d->sample_location_counts;
    RDNA4R.sampleLocationsExt = (f->sample_locations && rdna4_vkCmdSetSampleLocationsEXT != NULL &&
                                 RDNA4R.sampleLocationCounts != 0u) ? YES : NO;
    RDNA4R.a8UnormNative = f->a8_unorm_native ? YES : NO;
    RDNA4R.nullDescriptors = f->null_descriptor ? YES : NO;
    RDNA4R.unifiedLayouts = gm_dr_unified_layouts_enabled(&RDNA4R.coreDev) ? YES : NO;
    RDNA4R.dynamicRendering = f->dynamic_rendering ? YES : NO;
    RDNA4R.dynamicRenderingLocalRead = f->dynamic_rendering_local_read ? YES : NO;
    RDNA4R.shaderObject = f->shader_object ? YES : NO;
    RDNA4R.extendedDynamicState3 = f->extended_dynamic_state3 ? YES : NO;
    RDNA4R.logicOp = f->logic_op ? YES : NO;
    RDNA4R.eds2LogicOp = f->eds2_logic_op ? YES : NO;
    RDNA4R.eds3LogicOpEnable = f->eds3_logic_op_enable ? YES : NO;
    RDNA4R.eds3SampleMask = f->eds3_sample_mask ? YES : NO;
    RDNA4R.eds3ProvokingVertexMode = f->eds3_provoking_vertex_mode ? YES : NO;
    RDNA4R.provokingVertex = f->provoking_vertex ? YES : NO;
    RDNA4R.provokingVertexLast = f->provoking_vertex_last ? YES : NO;
    RDNA4R.customBorderColors = f->custom_border_colors ? YES : NO;
    RDNA4R.customBorderColorWithoutFormat = f->custom_border_color_without_format ? YES : NO;
    RDNA4R.descriptorBuffer = f->descriptor_buffer ? YES : NO;
    RDNA4R.pipelineBinary = f->pipeline_binary ? YES : NO;
    RDNA4R.variablePointers = f->variable_pointers ? YES : NO;
    RDNA4R.scalarBlockLayout = f->scalar_block_layout ? YES : NO;
    RDNA4R.maintenance4 = f->maintenance4 ? YES : NO;
    RDNA4R.synchronization2 = (f->synchronization2 && RDNA4R.cmdPipelineBarrier2 != NULL) ? YES : NO;
    RDNA4R.vulkanMemoryModel = f->vulkan_memory_model ? YES : NO;
    RDNA4R.vulkanMemoryModelDeviceScope = f->vulkan_memory_model_device_scope ? YES : NO;
    VkPhysicalDeviceFeatures ef = { .shaderInt64 = f->shader_int64 ? VK_TRUE : VK_FALSE };
    RDNA4R.shaderInt64 = (ef.shaderInt64 != VK_FALSE) ? YES : NO;
    RDNA4R.shaderFloat16 = f->shader_float16 ? YES : NO;
    RDNA4R.shaderInt16 = f->shader_int16 ? YES : NO;
    RDNA4R.shaderInt8 = f->shader_int8 ? YES : NO;
    RDNA4R.shaderIntegerDotProduct = f->shader_integer_dot_product ? YES : NO;
    RDNA4R.storageBuffer16BitAccess = f->storage_buffer_16bit ? YES : NO;
    RDNA4R.storageBuffer8BitAccess = f->storage_buffer_8bit ? YES : NO;
    RDNA4R.storageImageExtFormats = f->storage_image_ext_formats ? YES : NO;
    RDNA4R.storageImageReadWithoutFormat = f->storage_image_read_without_format ? YES : NO;
    RDNA4R.storageImageWriteWithoutFormat = f->storage_image_write_without_format ? YES : NO;
    RDNA4R.zeroInitWorkgroupMemory = f->zero_init_workgroup_memory ? YES : NO;
    RDNA4R.pipelineRobustness = f->pipeline_robustness ? YES : NO;
    RDNA4R.robustTexelBuffers = f->robust_buffer_access2 ? YES : NO;
    RDNA4R.robustBufferAccessUAB = f->robust_buffer_access_uab ? YES : NO;
    RDNA4R.robustImageAccess2 = f->robust_image_access2 ? YES : NO;
    RDNA4R.shaderResourceResidency = f->shader_resource_residency ? YES : NO;
    RDNA4R.shaderSplitBarrier = f->shader_split_barrier ? YES : NO;
    RDNA4R.fragmentStoresAndAtomics = f->fragment_stores_and_atomics ? YES : NO;
    RDNA4R.vertexStoresAndAtomics = f->vertex_stores_and_atomics ? YES : NO;
    RDNA4R.descriptorIndexing = f->descriptor_indexing ? YES : NO;
    RDNA4R.gpuArgumentTables = f->gpu_argument_tables ? YES : NO;
    RDNA4R.hostExt = f->external_memory_host ? YES : NO;
    RDNA4R.drmModExt = (f->image_drm_format_modifier && d->vk.get_pd_image_format_properties2 != NULL) ? YES : NO;
    RDNA4R.vertexDivisorExt = f->vertex_attribute_divisor ? YES : NO;
    RDNA4R.vertexZeroDivisor = f->vertex_zero_divisor ? YES : NO;
    RDNA4R.maxVertexDivisor = RDNA4R.vertexDivisorExt ? d->max_vertex_divisor : 1u;
    RDNA4R.sampleRateShading = f->sample_rate_shading ? YES : NO;
    RDNA4R.uniformTexelBuffers = (f->uniform_texel_buffers && d->vk.create_buffer_view && d->vk.destroy_buffer_view) ? YES : NO;
    RDNA4R.storageTexelBuffers = (f->storage_texel_buffers && d->vk.create_buffer_view && d->vk.destroy_buffer_view) ? YES : NO;
    RDNA4R.nonUniformSampledImages = f->non_uniform_sampled_images ? YES : NO;
    RDNA4R.nonUniformStorageImages = f->non_uniform_storage_images ? YES : NO;
    RDNA4R.nonUniformBuffers = f->non_uniform_buffers ? YES : NO;
    RDNA4R.samplerAnisotropy = f->sampler_anisotropy ? YES : NO;
    RDNA4R.samplerMirrorClamp = f->sampler_mirror_clamp ? YES : NO;
    RDNA4R.tessellation = f->tessellation ? YES : NO;
    RDNA4R.maxTessPatchSize = d->props.limits.maxTessellationPatchSize;
    RDNA4R.subgroupSize = d->subgroup_size ? d->subgroup_size : 32u;
    RDNA4R.minSubgroupSize = d->min_subgroup_size ? d->min_subgroup_size : 32u;
    RDNA4R.maxSubgroupSize = d->max_subgroup_size ? d->max_subgroup_size : 64u;
    RDNA4R.subgroupSizeControl = f->subgroup_size_control ? YES : NO;
    RDNA4R.computeFullSubgroups = f->compute_full_subgroups ? YES : NO;
    RDNA4R.computeDerivativesLinear = f->compute_derivatives_linear ? YES : NO;
    RDNA4R.computeDerivativesQuads = f->compute_derivatives_quads ? YES : NO;
    RDNA4R.multiLevelRayTracing = f->multi_level_ray_tracing ? YES : NO;

    /* Probe cooperative matrix configurations & derive FSR 3.1 / Tensor Matrix Wave32 capabilities. */
    g_matrixCaps = gm_probe_matrix_caps(d);
    const VkSubgroupFeatureFlags fsrOps = VK_SUBGROUP_FEATURE_BASIC_BIT |
        VK_SUBGROUP_FEATURE_ARITHMETIC_BIT | VK_SUBGROUP_FEATURE_QUAD_BIT;
    unsigned fsrWave = gm_fsr3_search_wave(
        RDNA4R.minSubgroupSize, RDNA4R.maxSubgroupSize, d->max_compute_workgroup_subgroups,
        (d->required_subgroup_size_stages & VK_SHADER_STAGE_COMPUTE_BIT) != 0,
        RDNA4R.subgroupSizeControl ? 1 : 0, RDNA4R.computeFullSubgroups ? 1 : 0);
    BOOL fsr3Compute = RDNA4R.computeDerivativesLinear && RDNA4R.storageImageExtFormats &&
        (RDNA4R.subgroupSize == 32u || RDNA4R.subgroupSize == 64u) &&
        fsrWave != 0u && ((d->subgroup_supported_ops & fsrOps) == fsrOps);
    RDNA4R.fsrSearchWave = fsr3Compute ? fsrWave : 0u;
    BOOL metal4Commands = (RDNA4R.cmdPipelineBarrier2 != NULL && RDNA4R.bufferAddress &&
                           d->vk.wait_semaphores != NULL && d->vk.create_semaphore != NULL &&
                           d->vk.destroy_semaphore != NULL);
    RDNA4R.tensorMatrixWave32 = (!d->is_ws && f->cooperative_matrix && f->shader_int64 &&
                                 g_matrixCaps.count > 0u && fsrWave == 32u &&
                                 RDNA4R.subgroupSizeControl && metal4Commands) ? YES : NO;

    /* Ray tracing pipeline properties/limits & Device Generated Commands limits. */
    RDNA4R.traceProperties = d->rt_pipeline_props;
    RDNA4R.traceLimits = d->props.limits;
    RDNA4R.tracePipeline = (f->ray_tracing_pipeline && RDNA4R.bufferAddress &&
                            RDNA4R.createTracePipeline != NULL && RDNA4R.traceGroupHandles != NULL &&
                            RDNA4R.cmdTraceRays != NULL &&
                            RDNA4R.traceProperties.maxRayRecursionDepth > 0u &&
                            RDNA4R.traceProperties.maxRayDispatchInvocationCount > 0u) ? YES : NO;
    BOOL dgcFns = (RDNA4R.vkCreateIndirectCommandsLayoutEXT != NULL &&
                   RDNA4R.vkDestroyIndirectCommandsLayoutEXT != NULL &&
                   RDNA4R.vkCreateIndirectExecutionSetEXT != NULL &&
                   RDNA4R.vkDestroyIndirectExecutionSetEXT != NULL &&
                   RDNA4R.vkUpdateIndirectExecutionSetPipelineEXT != NULL &&
                   RDNA4R.vkGetGeneratedCommandsMemoryRequirementsEXT != NULL &&
                   RDNA4R.vkCmdPreprocessGeneratedCommandsEXT != NULL &&
                   RDNA4R.vkCmdExecuteGeneratedCommandsEXT != NULL);
    RDNA4R.dgcOn = (f->dgc && dgcFns && d->dgc_props.maxIndirectSequenceCount > 0u) ? YES : NO;
    if (RDNA4R.dgcOn) {
        RDNA4R.dgcMaxSequences = d->dgc_props.maxIndirectSequenceCount;
        RDNA4R.dgcMaxPipelines = d->dgc_props.maxIndirectPipelineCount;
        RDNA4R.dgcMaxTokens = d->dgc_props.maxIndirectCommandsTokenCount;
        RDNA4R.dgcMaxStride = d->dgc_props.maxIndirectCommandsIndirectStride;
        RDNA4R.dgcMaxTokenOffset = d->dgc_props.maxIndirectCommandsTokenOffset;
        RDNA4R.dgcComputeIesOn = ((d->dgc_props.supportedIndirectCommandsShaderStagesPipelineBinding & VK_SHADER_STAGE_COMPUTE_BIT) != 0 &&
                                  d->dgc_props.maxIndirectPipelineCount > 0u) ? YES : NO;
    } else {
        RDNA4R.dgcMaxSequences = 0u;
        RDNA4R.dgcMaxPipelines = 0u;
        RDNA4R.dgcMaxTokens = 0u;
        RDNA4R.dgcMaxStride = 0u;
        RDNA4R.dgcMaxTokenOffset = 0u;
        RDNA4R.dgcComputeIesOn = NO;
    }

    RDNA4R.occOK = (d->vk.create_query_pool != NULL && d->vk.destroy_query_pool != NULL &&
                    d->vk.get_query_pool_results != NULL && d->vk.cmd_reset_query_pool != NULL &&
                    d->vk.cmd_begin_query != NULL && d->vk.cmd_end_query != NULL &&
                    d->vk.cmd_copy_query_pool_results != NULL) ? YES : NO;

    /* Create eager one-shot command pool shared by RDNA4R.opool and rdna4_oneshot(). */
    pthread_mutex_lock(&g_oneshotMu);
    if (g_oneshotPool == VK_NULL_HANDLE && d->vk.create_command_pool && d->dev != VK_NULL_HANDLE) {
        VkCommandPoolCreateInfo opc = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = RDNA4R.qfi,
        };
        (void)d->vk.create_command_pool(d->dev, &opc, NULL, &g_oneshotPool);
    }
    RDNA4R.opool = g_oneshotPool;
    pthread_mutex_unlock(&g_oneshotMu);

    /* Populate validated Metal 3 flags into RDNA4R from live hardware probe. */
    const rdna4dc_metal3_probe m3probe = gm_build_metal3_probe();
    const rdna4dc_metal3_caps m3 = rdna4dc_metal3_from_probe(&m3probe);
    RDNA4R.barycentric = m3.barycentric ? YES : NO;
    RDNA4R.atomicFloat = (m3.atomic_float_buffer || m3.atomic_float_shared || m3.atomic_float_image) ? YES : NO;
    RDNA4R.atomicFloat2 = m3.atomic_float_minmax ? YES : NO;
    RDNA4R.atomicInt64 = (m3.atomic_int64_buffer || m3.atomic_int64_shared) ? YES : NO;
    RDNA4R.meshShader = m3.mesh_shader ? YES : NO;
    RDNA4R.objectShader = m3.object_shader ? YES : NO;
    RDNA4R.deferredHostOps = m3.deferred_host_ops ? YES : NO;
    RDNA4R.accelStruct = m3.acceleration_structure ? YES : NO;
    RDNA4R.rayQuery = m3.ray_query ? YES : NO;
    RDNA4R.rtPositionFetch = m3.ray_tracing_position_fetch ? YES : NO;
    RDNA4R.timestampQuery = m3.timestamp_supported ? YES : NO;
    RDNA4R.timestampComputeAndGraphics = m3.timestamp_compute_and_graphics ? YES : NO;
    RDNA4R.timestampPeriod = m3.timestamp_period_ns;
    RDNA4R.timestampValidBits = m3.timestamp_valid_bits;
    RDNA4R.sparseBinding = m3.sparse_binding ? YES : NO;
    RDNA4R.sparseResidencyBuffer = m3.sparse_residency_buffer ? YES : NO;
    RDNA4R.sparseResidencyImage2D = m3.sparse_residency_image_2d ? YES : NO;
    RDNA4R.sparseResidencyImage3D = m3.sparse_residency_image_3d ? YES : NO;

    RDNA4R.calibratedTimestamps = (f->calibrated_timestamps && d->vk.get_device_proc_addr)
        ? (PFN_vkGetCalibratedTimestampsKHR)d->vk.get_device_proc_addr(d->dev, "vkGetCalibratedTimestampsKHR")
        : NULL;

    /* Extract real 8-hex prefix of RADV pipelineCacheUUID for namespaced radv-cache/<uuid8>. */
    char uuidHex[33];
    gm_hex_encode(d->props.pipelineCacheUUID, VK_UUID_SIZE, uuidHex);
    snprintf(RDNA4R.radvUuid8, sizeof(RDNA4R.radvUuid8), "%.8s", uuidHex);

    /* Startup RADV VK_IMAGE_TILING_LINEAR format + storage capability probe for ioaccel_vram. */
    uint32_t linMask = 0u;
    uint32_t linStorageMask = 0u;
    if (d->ok && d->pd != VK_NULL_HANDLE &&
        d->vk.get_pd_image_format_properties && d->vk.get_pd_format_properties) {
        static const struct {
            VkFormat fmt;
            uint32_t bit;
        } kLinearProbeFmts[] = {
            { VK_FORMAT_B8G8R8A8_UNORM,           GM_IOACCEL_LIN_FMT_BGRA8      },
            { VK_FORMAT_R8G8B8A8_UNORM,           GM_IOACCEL_LIN_FMT_RGBA8      },
            { VK_FORMAT_A2R10G10B10_UNORM_PACK32, GM_IOACCEL_LIN_FMT_BGR10A2    },
            { VK_FORMAT_R16G16B16A16_SFLOAT,      GM_IOACCEL_LIN_FMT_RGBA16F    },
            { VK_FORMAT_R8_UNORM,                 GM_IOACCEL_LIN_FMT_R8         },
            { VK_FORMAT_R8G8_UNORM,               GM_IOACCEL_LIN_FMT_RG8        },
            { VK_FORMAT_B8G8R8A8_SRGB,            GM_IOACCEL_LIN_FMT_BGRA8_SRGB },
            { VK_FORMAT_R8G8B8A8_SRGB,            GM_IOACCEL_LIN_FMT_RGBA8_SRGB },
            { VK_FORMAT_A2B10G10R10_UNORM_PACK32, GM_IOACCEL_LIN_FMT_RGB10A2    },
        };
        const VkImageUsageFlags probeUsage =
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        const VkFormatFeatureFlags reqFeats =
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        for (size_t i = 0u; i < sizeof(kLinearProbeFmts) / sizeof(kLinearProbeFmts[0]); ++i) {
            VkFormatProperties fp;
            memset(&fp, 0, sizeof(fp));
            d->vk.get_pd_format_properties(d->pd, kLinearProbeFmts[i].fmt, &fp);
            if ((fp.linearTilingFeatures & reqFeats) != reqFeats) continue;
            VkImageFormatProperties ifp;
            memset(&ifp, 0, sizeof(ifp));
            if (d->vk.get_pd_image_format_properties(
                    d->pd, kLinearProbeFmts[i].fmt, VK_IMAGE_TYPE_2D,
                    VK_IMAGE_TILING_LINEAR, probeUsage, 0u, &ifp) == VK_SUCCESS) {
                linMask |= kLinearProbeFmts[i].bit;
                if ((fp.linearTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0u) {
                    VkImageFormatProperties sifp;
                    memset(&sifp, 0, sizeof(sifp));
                    if (d->vk.get_pd_image_format_properties(
                            d->pd, kLinearProbeFmts[i].fmt, VK_IMAGE_TYPE_2D,
                            VK_IMAGE_TILING_LINEAR, probeUsage | VK_IMAGE_USAGE_STORAGE_BIT,
                            0u, &sifp) == VK_SUCCESS) {
                        linStorageMask |= kLinearProbeFmts[i].bit;
                    }
                }
            }
        }
    }
    RDNA4R.ioAccelLinearFmtMask = linMask;
    atomic_store_explicit(&g_ioAccelLinearStorageMask, linStorageMask, memory_order_release);
    RDNA4LOG("ioaccel linear format probe: mask=0x%x storage=0x%x (bgra8=%d bgr10a2=%d rgba16f=%d) "
             "importVramBo=%d importTimeline=%d rdna4nCall=%d",
             linMask, linStorageMask,
             (linStorageMask & GM_IOACCEL_LIN_FMT_BGRA8) ? 1 : 0,
             (linStorageMask & GM_IOACCEL_LIN_FMT_BGR10A2) ? 1 : 0,
             (linStorageMask & GM_IOACCEL_LIN_FMT_RGBA16F) ? 1 : 0,
             RDNA4R.radvImportVramBo != NULL ? 1 : 0,
             d->vk.radv_import_timeline_syncobj_v1 != NULL ? 1 : 0,
             RDNA4R.radvRdna4nCall != NULL ? 1 : 0);
}

static uint32_t gm_ioaccel_linear_fmt_bit(VkFormat vkFmt) {
    switch (vkFmt) {
    case VK_FORMAT_B8G8R8A8_UNORM:           return GM_IOACCEL_LIN_FMT_BGRA8;
    case VK_FORMAT_R8G8B8A8_UNORM:           return GM_IOACCEL_LIN_FMT_RGBA8;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return GM_IOACCEL_LIN_FMT_BGR10A2;
    case VK_FORMAT_R16G16B16A16_SFLOAT:      return GM_IOACCEL_LIN_FMT_RGBA16F;
    case VK_FORMAT_R8_UNORM:                 return GM_IOACCEL_LIN_FMT_R8;
    case VK_FORMAT_R8G8_UNORM:               return GM_IOACCEL_LIN_FMT_RG8;
    case VK_FORMAT_B8G8R8A8_SRGB:            return GM_IOACCEL_LIN_FMT_BGRA8_SRGB;
    case VK_FORMAT_R8G8B8A8_SRGB:            return GM_IOACCEL_LIN_FMT_RGBA8_SRGB;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return GM_IOACCEL_LIN_FMT_RGB10A2;
    default:                                 return 0u;
    }
}

GARNET_INTERNAL BOOL rdna4_ioaccel_linear_fmt_supported(VkFormat vkFmt) {
    const uint32_t bit = gm_ioaccel_linear_fmt_bit(vkFmt);
    return bit != 0u && (RDNA4R.ioAccelLinearFmtMask & bit) != 0u;
}

GARNET_INTERNAL BOOL rdna4_ioaccel_linear_storage_supported(VkFormat vkFmt) {
    const uint32_t bit = gm_ioaccel_linear_fmt_bit(vkFmt);
    return bit != 0u &&
           (atomic_load_explicit(&g_ioAccelLinearStorageMask, memory_order_acquire) & bit) != 0u;
}

static BOOL gm_alloc_bda_mapped_bo(size_t bytes, VkBuffer *outBuf, VkDeviceMemory *outMem,
                                   void **outPtr, uint64_t *outVa) {
    if (outBuf) *outBuf = VK_NULL_HANDLE;
    if (outMem) *outMem = VK_NULL_HANDLE;
    if (outPtr) *outPtr = NULL;
    if (outVa) *outVa = 0ull;
    if (!RDNA4R.ok || !RDNA4R.bufferAddress || bytes == 0u) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_buffer || !vk->get_buffer_memory_requirements || !vk->allocate_memory ||
        !vk->bind_buffer_memory || !vk->map_memory || !vk->get_buffer_device_address) {
        return NO;
    }

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)bytes,
        .usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    if (vk->create_buffer(RDNA4R.dev, &bci, NULL, &buf) != VK_SUCCESS || buf == VK_NULL_HANDLE)
        return NO;

    VkMemoryRequirements mr;
    memset(&mr, 0, sizeof(mr));
    vk->get_buffer_memory_requirements(RDNA4R.dev, buf, &mr);
    int mt = gm_vk_find_mem_type(&RDNA4R.mp, mr.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u);
    if (mt < 0) {
        if (vk->destroy_buffer) vk->destroy_buffer(RDNA4R.dev, buf, NULL);
        return NO;
    }

    VkMemoryAllocateFlagsInfo afi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &afi,
        .allocationSize = mr.size,
        .memoryTypeIndex = (uint32_t)mt,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem) != VK_SUCCESS || mem == VK_NULL_HANDLE) {
        if (vk->destroy_buffer) vk->destroy_buffer(RDNA4R.dev, buf, NULL);
        return NO;
    }
    void *ptr = NULL;
    if (vk->bind_buffer_memory(RDNA4R.dev, buf, mem, 0u) != VK_SUCCESS ||
        vk->map_memory(RDNA4R.dev, mem, 0u, mr.size, 0u, &ptr) != VK_SUCCESS || !ptr) {
        if (vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        if (vk->destroy_buffer) vk->destroy_buffer(RDNA4R.dev, buf, NULL);
        return NO;
    }
    VkBufferDeviceAddressInfo bda = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = buf,
    };
    uint64_t va = (uint64_t)vk->get_buffer_device_address(RDNA4R.dev, &bda);
    if (va == 0ull) {
        if (vk->unmap_memory) vk->unmap_memory(RDNA4R.dev, mem);
        if (vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        if (vk->destroy_buffer) vk->destroy_buffer(RDNA4R.dev, buf, NULL);
        return NO;
    }

    if (outBuf) *outBuf = buf;
    if (outMem) *outMem = mem;
    if (outPtr) *outPtr = ptr;
    if (outVa) *outVa = va;
    return YES;
}

/* Typed Mesa 27 RADV Darwin compute PM4 + timeline syncobj transport. */
typedef struct {
    gm_radv_submit_compute_pm4_v1_fn submit_fn;
    gm_radv_wait_seqno_v1_fn         wait_fn;
} gm_pm4_darwin_transport_t;

static gm_pm4_darwin_transport_t g_pm4Transport = { 0 };

#define GM_PM4_TL_REG_CAP 32u
typedef struct {
    uint32_t    khandle;
    VkSemaphore sem;
} gm_pm4_tl_entry_t;

static pthread_mutex_t   g_pm4TlMu = PTHREAD_MUTEX_INITIALIZER;
static gm_pm4_tl_entry_t g_pm4TlReg[GM_PM4_TL_REG_CAP];

GARNET_INTERNAL void rdna4_pm4_register_timeline_sem(uint32_t khandle, VkSemaphore sem) {
    if (khandle == 0u || sem == VK_NULL_HANDLE) return;
    pthread_mutex_lock(&g_pm4TlMu);
    int freeSlot = -1;
    for (uint32_t i = 0u; i < GM_PM4_TL_REG_CAP; ++i) {
        if (g_pm4TlReg[i].khandle == khandle) {
            g_pm4TlReg[i].sem = sem;
            pthread_mutex_unlock(&g_pm4TlMu);
            return;
        }
        if (freeSlot < 0 && g_pm4TlReg[i].khandle == 0u) freeSlot = (int)i;
    }
    if (freeSlot >= 0) {
        g_pm4TlReg[freeSlot].khandle = khandle;
        g_pm4TlReg[freeSlot].sem = sem;
    }
    pthread_mutex_unlock(&g_pm4TlMu);
}

GARNET_INTERNAL void rdna4_pm4_unregister_timeline_sem(uint32_t khandle) {
    if (khandle == 0u) return;
    pthread_mutex_lock(&g_pm4TlMu);
    for (uint32_t i = 0u; i < GM_PM4_TL_REG_CAP; ++i) {
        if (g_pm4TlReg[i].khandle == khandle) {
            g_pm4TlReg[i].khandle = 0u;
            g_pm4TlReg[i].sem = VK_NULL_HANDLE;
            break;
        }
    }
    pthread_mutex_unlock(&g_pm4TlMu);
}

static bool gm_pm4_query_tl_counter(void *ctx, uint32_t khandle, uint64_t *out_val) {
    (void)ctx;
    if (out_val) *out_val = 0ull;
    if (khandle == 0u || !out_val || !RDNA4R.ok || !RDNA4R.coreDev.vk.get_semaphore_counter_value)
        return false;
    VkSemaphore sem = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_pm4TlMu);
    for (uint32_t i = 0u; i < GM_PM4_TL_REG_CAP; ++i) {
        if (g_pm4TlReg[i].khandle == khandle) {
            sem = g_pm4TlReg[i].sem;
            break;
        }
    }
    pthread_mutex_unlock(&g_pm4TlMu);
    if (sem == VK_NULL_HANDLE) return false;
    uint64_t val = 0ull;
    if (RDNA4R.coreDev.vk.get_semaphore_counter_value(RDNA4R.dev, sem, &val) != VK_SUCCESS)
        return false;
    *out_val = val;
    return true;
}

GARNET_INTERNAL uint32_t rdna4_pm4_reclaim_ib_ring_timelines(void) {
    if (!RDNA4R.ok || RDNA4R.pm4IbSize == 0u) return 0u;
    return gm_pm4_ib_ring_reclaim_query(&RDNA4R.pm4IbRing, gm_pm4_query_tl_counter, NULL);
}

static int gm_pm4_darwin_submit_ib_timeline(void *ctx,
                                            uint32_t hw_ip_type,
                                            uint32_t ctx_id,
                                            const uint32_t *ib_dw,
                                            uint32_t len_dw,
                                            const radv_darwin_timeline_dep_v1 *waits,
                                            uint32_t num_waits,
                                            const radv_darwin_timeline_dep_v1 *signals,
                                            uint32_t num_signals,
                                            uint64_t timeout_ns,
                                            uint64_t *out_seq,
                                            uint32_t *out_flags) {
    (void)ctx_id;
    if (out_seq) *out_seq = 0ull;
    if (out_flags) *out_flags = 0u;
    gm_pm4_darwin_transport_t *tr = (gm_pm4_darwin_transport_t *)ctx;
    if (!tr || !tr->submit_fn || !ib_dw || len_dw == 0u || !RDNA4R.pm4IbPtr || RDNA4R.pm4IbVa == 0ull)
        return -1;
    const uint32_t bytes = len_dw * 4u;
    if (bytes > RDNA4R.pm4IbSize) return -1;

    VkQueue q = VK_NULL_HANDLE;
    uint32_t qClass = RADV_DARWIN_PM4_QUEUE_DEFAULT;
    gm_mutex_t *qmu = NULL;
    if (hw_ip_type == RDNA4N_HW_IP_COMPUTE) {
        q = RDNA4R.computeQ;
        qClass = RADV_DARWIN_PM4_QUEUE_COMPUTE;
        qmu = &RDNA4R.coreDev.compute_q_mu;
    } else if (hw_ip_type == RDNA4N_HW_IP_GFX) {
        q = RDNA4R.q;
        qClass = RADV_DARWIN_PM4_QUEUE_GFX;
        qmu = &RDNA4R.coreDev.queue_mu;
    } else {
        return -1;
    }
    if (q == VK_NULL_HANDLE || !qmu) return -1;

    uint32_t off = 0u;
    uint32_t slotTok = UINT32_MAX;
    if (!gm_pm4_ib_ring_alloc(&RDNA4R.pm4IbRing, bytes, &off, &slotTok)) {
        (void)rdna4_pm4_reclaim_ib_ring_timelines();
        if (!gm_pm4_ib_ring_alloc(&RDNA4R.pm4IbRing, bytes, &off, &slotTok)) {
            /* IB ring is full of unretired GPU work: fail closed to RADV (never overwrite in-flight IBs). */
            return -1;
        }
    }
    memcpy((uint8_t *)RDNA4R.pm4IbPtr + off, ib_dw, bytes);
    const uint64_t ibVa = RDNA4R.pm4IbVa + (uint64_t)off;

    uint64_t seqOut = 0ull;
    uint32_t flagsOut = 0u;
    radv_darwin_pm4_submit_v1 req;
    memset(&req, 0, sizeof(req));
    req.abi_version = RADV_DARWIN_PM4_SUBMIT_ABI_V1;
    req.struct_size = (uint32_t)sizeof(req);
    req.ib_va = ibVa;
    req.ib_dwords = len_dw;
    req.queue_class = qClass;
    req.ib_flags = 0u;
    req.waits = waits;
    req.num_waits = num_waits;
    req.signals = signals;
    req.num_signals = num_signals;
    req.timeout_ns = timeout_ns;
    req.out_seqno = &seqOut;
    req.out_flags = &flagsOut;

    gm_mutex_lock(qmu);
    int rc = tr->submit_fn(RDNA4R.dev, q, &req);
    gm_mutex_unlock(qmu);
    if (rc != 0) {
        gm_pm4_ib_ring_abort(&RDNA4R.pm4IbRing, slotTok);
        return rc;
    }

    const uint32_t sigKh = (num_signals > 0u && signals) ? signals[0].syncobj_handle : 0u;
    const uint64_t sigVal = (num_signals > 0u && signals) ? signals[0].value : 0ull;
    const bool deferred = (flagsOut & RADV_DARWIN_PM4_OUT_DEFERRED) != 0u;
    gm_pm4_ib_ring_commit_timeline(&RDNA4R.pm4IbRing, slotTok, hw_ip_type,
                                   seqOut, sigKh, sigVal, deferred);
    if (out_seq) *out_seq = seqOut;
    if (out_flags) *out_flags = flagsOut;
    return 0;
}

static int gm_pm4_darwin_submit_ib(void *ctx, uint32_t hw_ip_type, uint32_t ctx_id,
                                   const uint32_t *ib_dw, uint32_t len_dw, uint64_t *out_seq) {
    return gm_pm4_darwin_submit_ib_timeline(ctx, hw_ip_type, ctx_id, ib_dw, len_dw,
                                            NULL, 0u, NULL, 0u, 0ull, out_seq, NULL);
}

static int gm_pm4_darwin_wait_seq(void *ctx, uint32_t hw_ip_type, uint64_t seq, uint64_t timeout_ns) {
    gm_pm4_darwin_transport_t *tr = (gm_pm4_darwin_transport_t *)ctx;
    if (!tr || !tr->wait_fn || seq == 0ull) return 0;
    const uint32_t qClass = (hw_ip_type == RDNA4N_HW_IP_COMPUTE)
                                ? RADV_DARWIN_PM4_QUEUE_COMPUTE
                                : RADV_DARWIN_PM4_QUEUE_GFX;
    int rc = tr->wait_fn(RDNA4R.dev, qClass, seq, timeout_ns);
    if (rc == 0) {
        (void)gm_pm4_ib_ring_reclaim(&RDNA4R.pm4IbRing, hw_ip_type, seq);
    }
    return rc;
}

static void gm_init_v030_hotpaths(void) {
    /* Modern RADV managers: shader objects + descriptor buffer rings (automatic legacy fallback). */
    gm_so_mgr_init(&RDNA4R.shaderObjMgr, &RDNA4R.coreDev);
    (void)gm_db_mgr_init(&RDNA4R.descBufMgr, &RDNA4R.coreDev,
                         GM_DB_DEFAULT_RES_RING_BYTES, GM_DB_DEFAULT_SMP_RING_BYTES);

    /* Native GFX12 PM4 IB ring + optional WS2D code heap (opt-in via GARNET_NATIVE_PM4=1;
     * uses typed radv_darwin_submit_compute_pm4_v1 / radv_darwin_wait_seqno_v1 and fails closed). */
    const uint32_t gcVer = gm_hotpath_derive_gc_version(RDNA4R.coreDev.props.deviceID);
    gm_pm4_shader_cache_t *pm4CachePtr = NULL;
    gm_hotpath_submit_ops_t submitOps;
    memset(&submitOps, 0, sizeof(submitOps));
    if (gm_pm4_runtime_enabled(NULL)) {
        const size_t codeHeapBytes = 4u * 1024u * 1024u;
        const size_t ibRingBytes = 256u * 1024u;
        if (gm_alloc_bda_mapped_bo(codeHeapBytes, &RDNA4R.pm4CodeBuf, &RDNA4R.pm4CodeMem,
                                   &RDNA4R.pm4CodePtr, &RDNA4R.pm4CodeVa)) {
            char pm4DiskDir[GM_XLATE_PATH_MAX] = { 0 };
            if (RDNA4R.cachePlan.disk_writes_allowed && RDNA4R.cachePlan.cache_root[0]) {
                snprintf(pm4DiskDir, sizeof(pm4DiskDir), "%s/pm4-shaders", RDNA4R.cachePlan.cache_root);
                (void)mkdir(pm4DiskDir, 0700);
            }
            if (gm_pm4_shader_cache_init(&RDNA4R.pm4ShaderCache, gcVer, RDNA4R.pm4CodeVa,
                                         (uint8_t *)RDNA4R.pm4CodePtr, codeHeapBytes,
                                         GM_PM4_CACHE_DEFAULT_SLOTS,
                                         pm4DiskDir[0] ? pm4DiskDir : NULL) == GM_PM4_OK) {
                RDNA4R.pm4CacheReady = YES;
                pm4CachePtr = &RDNA4R.pm4ShaderCache;
            }
        }

        gm_radv_submit_compute_pm4_v1_fn submitFn = RDNA4R.coreDev.vk.radv_submit_compute_pm4_v1;
        gm_radv_wait_seqno_v1_fn waitFn = RDNA4R.coreDev.vk.radv_wait_seqno_v1;
        if (submitFn && waitFn &&
            gm_alloc_bda_mapped_bo(ibRingBytes, &RDNA4R.pm4IbBuf, &RDNA4R.pm4IbMem,
                                   &RDNA4R.pm4IbPtr, &RDNA4R.pm4IbVa)) {
            RDNA4R.pm4IbSize = (uint32_t)ibRingBytes;
            RDNA4R.pm4CtxId = 0u;
            gm_pm4_ib_ring_init(&RDNA4R.pm4IbRing, (uint32_t)ibRingBytes);
            g_pm4Transport.submit_fn = submitFn;
            g_pm4Transport.wait_fn = waitFn;
            submitOps.ctx = &g_pm4Transport;
            submitOps.submit_ib_fn = gm_pm4_darwin_submit_ib;
            submitOps.submit_ib_timeline_fn = gm_pm4_darwin_submit_ib_timeline;
            submitOps.wait_seq_fn = gm_pm4_darwin_wait_seq;
        }
    }

    gm_hotpath_router_init(&RDNA4R.hotpathRouter, &RDNA4R.coreDev,
                           &RDNA4R.shaderObjMgr, &RDNA4R.descBufMgr,
                           pm4CachePtr, gcVer, &submitOps);
}

/* ---- Stack-safe Vulkan compiler trampolines ----
 * RADV's vkCreateShadersEXT / vkCreateGraphicsPipelines / vkCreateComputePipelines
 * (NIR + ACO + ShaderObj) can consume >235 KiB of stack, overflowing small-stack
 * render threads (e.g. Firefox GPU Helper Renderer 264 KiB, GCD workers 512 KiB).
 * Offload those calls onto RDNA4R.xlateCtx.pool (64 MiB stack) when caller headroom is tight. */
static PFN_vkCreateGraphicsPipelines g_rawVkCreateGraphicsPipelines = NULL;
static PFN_vkCreateComputePipelines  g_rawVkCreateComputePipelines  = NULL;
static PFN_vkCreateShadersEXT        g_rawVkCreateShadersEXT        = NULL;

static inline BOOL gm_vk_compiler_needs_worker_stack(void) {
    if (!RDNA4R.xlateCtx.pool_ready) return NO;
#ifdef __APPLE__
    pthread_t self = pthread_self();
    const size_t total = pthread_get_stacksize_np(self);
    if (total < (2u * 1024u * 1024u)) return YES;
    const uintptr_t top = (uintptr_t)pthread_get_stackaddr_np(self);
    const uintptr_t lo = (top >= total) ? (top - total) : 0u;
    volatile uintptr_t spAnchor = 0u;
    const uintptr_t sp = (uintptr_t)&spAnchor;
    return (sp >= lo && sp <= top && (sp - lo) < (1024u * 1024u)) ? YES : NO;
#else
    return NO;
#endif
}

typedef struct {
    VkDevice device;
    VkPipelineCache pipelineCache;
    uint32_t createInfoCount;
    const VkGraphicsPipelineCreateInfo *pCreateInfos;
    const VkAllocationCallbacks *pAllocator;
    VkPipeline *pPipelines;
    VkResult result;
} GMVkCreateGfxPipeJob;

static void *gm_vk_create_gfx_pipe_job_fn(void *opaque) {
    GMVkCreateGfxPipeJob *j = (GMVkCreateGfxPipeJob *)opaque;
    j->result = g_rawVkCreateGraphicsPipelines(
        j->device, j->pipelineCache, j->createInfoCount, j->pCreateInfos, j->pAllocator, j->pPipelines);
    return NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL gm_vk_create_graphics_pipelines_safe(
    VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo *pCreateInfos, const VkAllocationCallbacks *pAllocator,
    VkPipeline *pPipelines) {
    if (!g_rawVkCreateGraphicsPipelines) return VK_ERROR_INITIALIZATION_FAILED;
    if (gm_vk_compiler_needs_worker_stack()) {
        GMVkCreateGfxPipeJob job = {
            device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines,
            VK_ERROR_INITIALIZATION_FAILED,
        };
        if (garnet_xlate_pool_run(&RDNA4R.xlateCtx.pool, gm_vk_create_gfx_pipe_job_fn, &job) == 0) {
            return job.result;
        }
    }
    return g_rawVkCreateGraphicsPipelines(
        device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
}

typedef struct {
    VkDevice device;
    VkPipelineCache pipelineCache;
    uint32_t createInfoCount;
    const VkComputePipelineCreateInfo *pCreateInfos;
    const VkAllocationCallbacks *pAllocator;
    VkPipeline *pPipelines;
    VkResult result;
} GMVkCreateCompPipeJob;

static void *gm_vk_create_comp_pipe_job_fn(void *opaque) {
    GMVkCreateCompPipeJob *j = (GMVkCreateCompPipeJob *)opaque;
    j->result = g_rawVkCreateComputePipelines(
        j->device, j->pipelineCache, j->createInfoCount, j->pCreateInfos, j->pAllocator, j->pPipelines);
    return NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL gm_vk_create_compute_pipelines_safe(
    VkDevice device, VkPipelineCache pipelineCache, uint32_t createInfoCount,
    const VkComputePipelineCreateInfo *pCreateInfos, const VkAllocationCallbacks *pAllocator,
    VkPipeline *pPipelines) {
    if (!g_rawVkCreateComputePipelines) return VK_ERROR_INITIALIZATION_FAILED;
    if (gm_vk_compiler_needs_worker_stack()) {
        GMVkCreateCompPipeJob job = {
            device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines,
            VK_ERROR_INITIALIZATION_FAILED,
        };
        if (garnet_xlate_pool_run(&RDNA4R.xlateCtx.pool, gm_vk_create_comp_pipe_job_fn, &job) == 0) {
            return job.result;
        }
    }
    return g_rawVkCreateComputePipelines(
        device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
}

typedef struct {
    VkDevice device;
    uint32_t createInfoCount;
    const VkShaderCreateInfoEXT *pCreateInfos;
    const VkAllocationCallbacks *pAllocator;
    VkShaderEXT *pShaders;
    VkResult result;
} GMVkCreateShadersJob;

static void *gm_vk_create_shaders_job_fn(void *opaque) {
    GMVkCreateShadersJob *j = (GMVkCreateShadersJob *)opaque;
    j->result = g_rawVkCreateShadersEXT(
        j->device, j->createInfoCount, j->pCreateInfos, j->pAllocator, j->pShaders);
    return NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL gm_vk_create_shaders_ext_safe(
    VkDevice device, uint32_t createInfoCount, const VkShaderCreateInfoEXT *pCreateInfos,
    const VkAllocationCallbacks *pAllocator, VkShaderEXT *pShaders) {
    if (!g_rawVkCreateShadersEXT) return VK_ERROR_INITIALIZATION_FAILED;
    if (gm_vk_compiler_needs_worker_stack()) {
        GMVkCreateShadersJob job = {
            device, createInfoCount, pCreateInfos, pAllocator, pShaders,
            VK_ERROR_INITIALIZATION_FAILED,
        };
        if (garnet_xlate_pool_run(&RDNA4R.xlateCtx.pool, gm_vk_create_shaders_job_fn, &job) == 0) {
            return job.result;
        }
    }
    return g_rawVkCreateShadersEXT(device, createInfoCount, pCreateInfos, pAllocator, pShaders);
}

static void gm_install_vk_compiler_stack_guards(void) {
    if (RDNA4R.coreDev.vk.create_graphics_pipelines) {
        g_rawVkCreateGraphicsPipelines = RDNA4R.coreDev.vk.create_graphics_pipelines;
        RDNA4R.coreDev.vk.create_graphics_pipelines = gm_vk_create_graphics_pipelines_safe;
        if (vkCreateGraphicsPipelines) vkCreateGraphicsPipelines = gm_vk_create_graphics_pipelines_safe;
    }
    if (RDNA4R.coreDev.vk.create_compute_pipelines) {
        g_rawVkCreateComputePipelines = RDNA4R.coreDev.vk.create_compute_pipelines;
        RDNA4R.coreDev.vk.create_compute_pipelines = gm_vk_create_compute_pipelines_safe;
        if (vkCreateComputePipelines) vkCreateComputePipelines = gm_vk_create_compute_pipelines_safe;
    }
    if (RDNA4R.coreDev.vk.create_shaders) {
        g_rawVkCreateShadersEXT = RDNA4R.coreDev.vk.create_shaders;
        RDNA4R.coreDev.vk.create_shaders = gm_vk_create_shaders_ext_safe;
    }
}

static void gm_atexit_close_m2vrt(void) {
    if (RDNA4R.m2vrt.active) {
        gm2vrt_runtime_close(&RDNA4R.m2vrt);
    }
}

static void gm_open_m2vrt_runtime(void) {
    if (RDNA4R.m2vrt.active) return;
    char libPath[PATH_MAX] = { 0 };
    const char *envLib = garnet_getenv("GARNET_M2VRT_LIB");
    if (envLib && envLib[0]) {
        snprintf(libPath, sizeof(libPath), "%s", envLib);
    } else {
        char resDir[PATH_MAX] = { 0 };
        if (gm_darwin_bundle_res_dir(NULL, resDir, sizeof(resDir)) == 0 && resDir[0]) {
            snprintf(libPath, sizeof(libPath), "%s/%s", resDir, GM2VRT_LIB_NAME);
        }
    }
    if (!libPath[0] || access(libPath, R_OK) != 0) return;

    char errBuf[256] = { 0 };
    const char *cacheDir = RDNA4R.cachePlan.xlate_dir[0] ? RDNA4R.cachePlan.xlate_dir : NULL;
    if (gm2vrt_runtime_open_device(&RDNA4R.m2vrt, libPath, cacheDir, errBuf, sizeof(errBuf)) == 0) {
        atexit(gm_atexit_close_m2vrt);
        RDNA4LOG("garnet-m2vrt runtime active (abi=%u rt=%u mesh=%u gpl=%u wmma32=%u sparse=%u ext_sync=%u gl_parity=%u)",
                 RDNA4R.m2vrt.caps.abi_version,
                 (unsigned)RDNA4R.m2vrt.caps.supports_raytracing,
                 (unsigned)RDNA4R.m2vrt.caps.supports_mesh_shaders,
                 (unsigned)RDNA4R.m2vrt.caps.supports_gpl,
                 (unsigned)RDNA4R.m2vrt.caps.supports_wave32_wmma,
                 (unsigned)RDNA4R.m2vrt.caps.supports_sparse_binding,
                 (unsigned)RDNA4R.m2vrt.caps.supports_opaque_fd_timeline,
                 (unsigned)RDNA4R.m2vrt.caps.supports_gl_render_parity);
    } else if (errBuf[0]) {
        RDNA4LOG_WARN("garnet-m2vrt runtime open declined: %s", errBuf);
    }
}

static void gm_open_radv_attempt(void) {
    pthread_once(&g_gateOnce, gm_init_gate_once);

    /* Query live free disk space before configuring Mesa shader cache env vars. */
    char userCacheDir[GM_XLATE_PATH_MAX] = { 0 };
    (void)gm_darwin_user_cache_dir(NULL, userCacheDir, sizeof(userCacheDir));
    uint64_t freeBytes = UINT64_C(64) << 30;
    struct statvfs svfs;
    if (statvfs(userCacheDir[0] ? userCacheDir : "/private/var/tmp", &svfs) == 0) {
        freeBytes = (uint64_t)svfs.f_bavail * (uint64_t)svfs.f_frsize;
    }

    const char *noDiskEnv = garnet_getenv("GARNET_NO_DISK_CACHE");
    bool noDisk = (noDiskEnv && strcmp(noDiskEnv, "1") == 0);

    /* Pre-open cache tier plan: enforce WindowServer & low-space MESA_SHADER_CACHE_DISABLE=true
     * BEFORE vkCreateInstance(), deriving real xlate key from live translator/profile fingerprint. */
    char preXlateKey[65];
    NSString *xlLibPath = rdna4x_xlib_path();
    uint8_t xlUuidBytes[16] = { 0 };
    char xlUuidHex[33] = { 0 };
    if (xlLibPath.length && rdna4x_file_uuid(xlLibPath.fileSystemRepresentation, xlUuidBytes))
        gm_hex_encode(xlUuidBytes, sizeof(xlUuidBytes), xlUuidHex);
    NSString *xlUuid = xlUuidHex[0] ? [NSString stringWithUTF8String:xlUuidHex] : @"";
    NSString *preFp = [NSString stringWithFormat:@"%s-%@-%s",
                       GM_XLATE_V4_KEY_TAG, xlUuid, RDNA4R.osVersion];
    gm_sha256_hex(preFp.UTF8String, strlen(preFp.UTF8String), preXlateKey);

    /* Derive provisional radv binary hash so MESA_SHADER_CACHE_DIR is namespaced per RADV build. */
    char radvUuid8[16] = { 0 };
    NSBundle *b = [NSBundle bundleForClass:GarnetDevice.class];
    NSString *resRadv = b.resourcePath.length
        ? [b.resourcePath stringByAppendingPathComponent:@"libvulkan_radeon.dylib"] : nil;
    NSString *fwRadv = b.privateFrameworksPath.length
        ? [b.privateFrameworksPath stringByAppendingPathComponent:@"libvulkan_radeon.dylib"] : nil;
    NSString *radvPath = (resRadv.length && access(resRadv.fileSystemRepresentation, R_OK) == 0)
        ? resRadv : (fwRadv ?: @"libvulkan_radeon.dylib");
    uint8_t radvUuidBytes[16] = { 0 };
    char radvUuidHex[33] = { 0 };
    if (rdna4x_file_uuid(radvPath.fileSystemRepresentation, radvUuidBytes))
        gm_hex_encode(radvUuidBytes, sizeof(radvUuidBytes), radvUuidHex);
    snprintf(radvUuid8, sizeof(radvUuid8), "%.8s", radvUuidHex[0] ? radvUuidHex : "radv0000");

    gm_cache_plan_tiers(rdna4_is_ws() ? true : false, rdna4x_sandboxed() ? true : false,
                        noDisk, getenv("HOME"), userCacheDir[0] ? userCacheDir : NULL,
                        garnet_getenv("GARNET_PCACHE_DIR"), getprogname(),
                        preXlateKey, radvUuid8, getenv("MESA_SHADER_CACHE_MAX_SIZE"),
                        freeBytes, &RDNA4R.cachePlan);

    gm_platform_ops_t plat = gm_default_platform();
    plat.defer_pipecache_load = true;
    gm_mesa_cache_env_guard_t mesaEnvGuard;
    gm_mesa_cache_env_init(&mesaEnvGuard);
    if (RDNA4R.cachePlan.mesa_cache_disable) {
        (void)gm_mesa_cache_env_set(&mesaEnvGuard, &plat, "MESA_SHADER_CACHE_DISABLE", "true", 1);
    } else {
        (void)gm_mesa_cache_env_set(&mesaEnvGuard, &plat, "MESA_SHADER_CACHE_DISABLE", "false", 0);
        if (RDNA4R.cachePlan.radv_dir[0])
            (void)gm_mesa_cache_env_set(&mesaEnvGuard, &plat, "MESA_SHADER_CACHE_DIR", RDNA4R.cachePlan.radv_dir, 1);
        if (RDNA4R.cachePlan.mesa_max_size[0])
            (void)gm_mesa_cache_env_set(&mesaEnvGuard, &plat, "MESA_SHADER_CACHE_MAX_SIZE", RDNA4R.cachePlan.mesa_max_size, 0);
    }

    /* Requested GPL / dynamic-state-3 / RT extensions configured on Vulkan device open. */
    static const char *const kGplExts[] = {
        VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME,
    };
    (void)kGplExts;

    struct stat st;
    BOOL nogpl = (stat(GARNET_NOGPL_FILE, &st) == 0);
    (void)nogpl;

    /* Load libvulkan_radeon.dylib once and populate the real gm_vk_dispatch_t table. */
    if (!g_radvHandle) {
        g_radvHandle = gm_open_radv_dylib();
    }
    gm_vk_dispatch_t vk;
    if (!gm_populate_radv_dispatch_preopen(g_radvHandle, &vk)) {
        gm_mesa_cache_env_restore(&mesaEnvGuard, &plat);
        RDNA4LOG_ERR("failed to load libvulkan_radeon.dylib Vulkan entry points");
        return;
    }
    /* WindowServer and root tools keep Mesa's default GarnetDriver route for scanout/diag selectors. */
    if (rdna4_is_ws() || g_admission.proc_class == GM_PROC_ROOT) {
        vk.radv_set_service_class = NULL;
    }

    VkResult openR = gm_vk_device_open(&RDNA4R.coreDev, &vk, &plat, rdna4_is_ws() ? true : false);
    gm_mesa_cache_env_restore(&mesaEnvGuard, &plat);
    if (openR != VK_SUCCESS) {
        return;
    }

    gm_resolve_device_ext_procs(&RDNA4R.coreDev);
    gm_sync_radv_facade_from_core();

    /* Derive live pipeline cache key from real Vulkan physical device vendorID/deviceID/UUID. */
    char pcKey[65];
    rdna4pc_derive_key_v3(RDNA4R.coreDev.props.vendorID, RDNA4R.coreDev.props.deviceID,
                          RDNA4R.coreDev.props.pipelineCacheUUID, VK_UUID_SIZE,
                          pcKey, sizeof(pcKey));
    (void)pcKey;

    /* Add the live device feature profile to the xlate key & write .keymeta for UUID-aware pruning. */
    char liveXlateKey[65];
    uint8_t profFp[32] = { 0 };
    (void)rdna4x_v4_profile_fingerprint(profFp);
    gm_xlate_dir_key(liveXlateKey, xlUuidHex, RDNA4R.osVersion, profFp);
    gm_cache_plan_tiers(rdna4_is_ws() ? true : false, rdna4x_sandboxed() ? true : false,
                        noDisk, getenv("HOME"), userCacheDir[0] ? userCacheDir : NULL,
                        garnet_getenv("GARNET_PCACHE_DIR"), getprogname(),
                        liveXlateKey, RDNA4R.radvUuid8[0] ? RDNA4R.radvUuid8 : radvUuid8,
                        getenv("MESA_SHADER_CACHE_MAX_SIZE"), freeBytes, &RDNA4R.cachePlan);

    if (RDNA4R.cachePlan.disk_writes_allowed && RDNA4R.cachePlan.xlate_dir[0] == '/') {
        (void)gm_cache_write_keymeta(RDNA4R.cachePlan.xlate_dir,
                                     xlUuid.length ? xlUuid.UTF8String : "xl-none",
                                     RDNA4R.osVersion);
    }

    /* Wire PID-safe pipecache crash sentinel, load persisted or RO-seeded cache once,
     * create RDNA4R.coreDev.pc / RDNA4R.pc directly (zero duplicate load or merge), & register exit flush. */
    {
        uint8_t *blob = NULL;
        size_t blobLen = 0u;
        char sentinel[GM_XLATE_PATH_MAX] = { 0 };
        bool haveSent = false;
        if (RDNA4R.cachePlan.pipecache_path[0]) {
            snprintf(RDNA4R.coreDev.cache_path, sizeof(RDNA4R.coreDev.cache_path),
                     "%s", RDNA4R.cachePlan.pipecache_path);
            snprintf(RDNA4R.coreDev.seed_path, sizeof(RDNA4R.coreDev.seed_path),
                     "%s", RDNA4R.cachePlan.pipecache_ro_seed);
            RDNA4R.coreDev.disk_cache_enabled = RDNA4R.cachePlan.disk_writes_allowed;

            (void)gm_pipecache_reap_crashed_loading(RDNA4R.cachePlan.pipecache_path, (int)getpid(), NULL);
            haveSent = (gm_pipecache_loading_begin(RDNA4R.cachePlan.pipecache_path,
                                                   (int)getpid(), sentinel, sizeof(sentinel)) == 0);
            int loaded = gm_pipecache_load_blob(&RDNA4R.coreDev, RDNA4R.cachePlan.pipecache_path, &blob, &blobLen);
            if (loaded != 0 && !rdna4_is_ws() && RDNA4R.cachePlan.pipecache_ro_seed[0]) {
                loaded = gm_pipecache_load_blob(&RDNA4R.coreDev, RDNA4R.cachePlan.pipecache_ro_seed, &blob, &blobLen);
                if (loaded == 0) {
                    RDNA4LOG("pipeline cache seeded read-only from %s", RDNA4R.cachePlan.pipecache_ro_seed);
                }
            }
            if (loaded == 0 && blob && blobLen > 0u) {
                if (rdna4pc_over_cap(blobLen, rdna4_is_ws() ? GM_PIPECACHE_CAP_WS : GM_PIPECACHE_CAP_APP)) {
                    RDNA4LOG("pipeline cache over cap (%zu B); seeded read-only from cache", blobLen);
                }
            } else {
                free(blob);
                blob = NULL;
                blobLen = 0u;
            }
        }
        if (RDNA4R.coreDev.vk.create_pipeline_cache) {
            VkPipelineCacheCreateInfo pcci = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                .initialDataSize = blobLen,
                .pInitialData = blob,
            };
            VkPipelineCache pc = VK_NULL_HANDLE;
            VkResult pcr = RDNA4R.coreDev.vk.create_pipeline_cache(RDNA4R.dev, &pcci, NULL, &pc);
            if (pcr != VK_SUCCESS && blobLen > 0u) {
                pcci.initialDataSize = 0u;
                pcci.pInitialData = NULL;
                pcr = RDNA4R.coreDev.vk.create_pipeline_cache(RDNA4R.dev, &pcci, NULL, &pc);
            }
            if (pcr == VK_SUCCESS) {
                RDNA4R.coreDev.pc = pc;
                RDNA4R.pc = pc;
            }
        }
        free(blob);
        if (haveSent) gm_pipecache_loading_end(sentinel);
        if (RDNA4R.cachePlan.pipecache_path[0]) {
            atexit(gm_atexit_flush_pipecache);
        }
    }

    RDNA4P.on = YES;
    RDNA4P.bmr2 = YES;
    gm_memory_pool_init(&RDNA4P.core, &RDNA4R.coreDev,
                        garnet_pool_recycle_cap(RDNA4R.coreDev.bar.vram_bytes));
    gm_memory_pool_set_poll_extra(&RDNA4P.core, gm_pool_poll_azero_cb, NULL);
    gm_memory_pool_set_oom_flush(&RDNA4P.core, gm_pool_oom_flush_cb, NULL);
#ifdef __APPLE__
    gm_darwin_init_grnt_tiers();
    if (RDNA4R.vramPressure.reap_recycled) {
        gm_memory_pool_reap(&RDNA4P.core,
                            atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire),
                            rdna4_now() + GM_POOL_IDLE_RELEASE_NS + 1ull);
    }
#endif
    (void)gm_bytes_pool_init(&RDNA4R.bytesPool, &RDNA4R.coreDev, &RDNA4P.core,
                             GM_BYTES_RING_DEFAULT_CHUNK_BYTES,
                             GM_BYTES_RING_DEFAULT_POOL_CAP);
    gm_managed_mgr_init(&RDNA4R.managedMgr, &RDNA4R.coreDev, &RDNA4P.core,
                        RDNA4R.coreDev.bar.vram_bytes);
    gm_pipeline_mgr_init(&RDNA4R.pipeMgr, &RDNA4R.coreDev, sysconf(_SC_NPROCESSORS_ONLN));
    gm_sampler_mgr_init(&RDNA4R.samplerMgr, &RDNA4R.coreDev, 4096u);
    {
        const VkPhysicalDeviceVulkan12Properties *dl = &RDNA4R.descriptorLimits;
        uint32_t maxSampled = dl->maxDescriptorSetUpdateAfterBindSampledImages ?: 4096u;
        uint32_t maxStorage = dl->maxDescriptorSetUpdateAfterBindStorageImages ?: 4096u;
        uint32_t maxSamps   = dl->maxDescriptorSetUpdateAfterBindSamplers      ?: 3072u;
        rdna4x_v4_heap_caps_t blCaps = rdna4x_v4_clamp_heap_caps(
            maxSampled, maxStorage, maxSamps, maxSampled, maxStorage);
        blCaps = rdna4x_v4_scale_heap_caps_for_budget(
            blCaps, gm_vk_host_visible_vram_bytes(&RDNA4R.coreDev), rdna4_is_ws() ? 1 : 0);
        uint32_t texCap = blCaps.tex_slots ? blCaps.tex_slots : 65536u;
        if (texCap > 65536u) texCap = 65536u;
        uint32_t smpCap = blCaps.samplers_per_array ? blCaps.samplers_per_array : 1024u;
        if (smpCap > 4000u) smpCap = 4000u;
        gm_bindless_heap_init(&RDNA4R.bindlessHeap, texCap);
        gm_bindless_heap_set_encode_gate(&RDNA4R.bindlessHeap,
                                         &RDNA4P.core.submitted_serial,
                                         &RDNA4P.core.active_encode_cbs,
                                         &RDNA4P.core.abandoned_encode_watermark);
        gm_bindless_heap_init(&RDNA4R.samplerBindlessHeap, smpCap);
        gm_bindless_heap_set_encode_gate(&RDNA4R.samplerBindlessHeap,
                                         &RDNA4P.core.submitted_serial,
                                         &RDNA4P.core.active_encode_cbs,
                                         &RDNA4P.core.abandoned_encode_watermark);
    }
    (void)gm_shader_xlate_ctx_init(&RDNA4R.xlateCtx, sysconf(_SC_NPROCESSORS_ONLN),
                                   GARNET_XLATE_POOL_STACK_BYTES,
                                   RDNA4R.cachePlan.xlate_dir, NULL, false);
    gm_install_vk_compiler_stack_guards();
    gm_init_v030_hotpaths();
    gm_open_m2vrt_runtime();

    /* Async background cache hygiene: stale-key UUID pruning + inactive RADV dir pruning + 90%->70% trim. */
    if (RDNA4R.cachePlan.cache_root[0]) {
        gm_cache_tier_plan_t asyncPlan = RDNA4R.cachePlan;
        NSString *xlUuidCopy = [xlUuid copy] ?: @"xl-none";
        NSString *liveKeyCopy = [NSString stringWithUTF8String:liveXlateKey];
        NSString *osVerCopy = [NSString stringWithUTF8String:RDNA4R.osVersion];
        NSString *radvU8Copy = [NSString stringWithUTF8String:RDNA4R.radvUuid8[0] ? RDNA4R.radvUuid8 : radvUuid8];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0), ^{
#ifdef __APPLE__
            (void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_THROTTLE);
#endif
            uint64_t nowSec = (uint64_t)time(NULL);
            if (asyncPlan.xlate_parent[0]) {
                (void)gm_cache_prune_stale_keys(asyncPlan.xlate_parent, liveKeyCopy.UTF8String,
                                                xlUuidCopy.UTF8String, osVerCopy.UTF8String,
                                                nowSec, freeBytes);
            }
            if (asyncPlan.radv_parent[0]) {
                (void)gm_cache_prune_radv_dirs(asyncPlan.radv_parent, radvU8Copy.UTF8String,
                                               nowSec, freeBytes);
            }
            (void)gm_cache_trim_tier(asyncPlan.cache_root, asyncPlan.effective_budget_bytes,
                                     nowSec, asyncPlan.radv_dir[0] ? asyncPlan.radv_dir : NULL, NULL);
        });
    }

    if (rdna4_is_ws()) {
        rdna4_dp_prewarm(2u);
        rdna4_gpl_prewarm_start();
    } else {
        rdna4_attach_video_bridge();
    }
}

GARNET_INTERNAL BOOL rdna4_radv_open(NSError **err) {
    if (atomic_load_explicit(&g_radvOpenDone, memory_order_acquire)) {
        return RDNA4R.ok;
    }
    pthread_mutex_lock(&g_radvOpenMu);
    if (!atomic_load_explicit(&g_radvOpenDone, memory_order_acquire)) {
        gm_open_radv_attempt();
        if (RDNA4R.ok) {
            atomic_store_explicit(&g_radvOpenDone, true, memory_order_release);
        }
    }
    const BOOL ok = RDNA4R.ok;
    pthread_mutex_unlock(&g_radvOpenMu);
    if (!ok && err) {
        *err = rdna4_err(1, @"RADV Vulkan backend failed to open");
    }
    return ok;
}

#endif /* GARNET_ARGUMENT_LIMIT_SNAPSHOT_ONLY */
