#include "garnet_va_gva_bridge.h"

#ifdef __APPLE__

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#ifdef GARNET_VA_GVA_WITH_VT
#include "garnet_va_gva_parameters.h"
#include <IOSurface/IOSurface.h>
#include "../garnet-vt/garnet_vt_device.h"
#include "../garnet-vt/garnet_vt_engine.h"
#include "../garnet-vt/garnet_vt_iosurface.h"

#define GARNET_VT_FOURCC_AVC1           0x61766331u /* 'avc1' */
#define GARNET_VT_FOURCC_HVC1           0x68766331u /* 'hvc1' */
#define GARNET_VT_WAIT_TIMEOUT_NS       2000000000ull
#define GARNET_VT_FENCE_TABLE_SLOTS     128u

enum garnet_apple_fence_state {
    GARNET_APPLE_FENCE_FREE = 0,
    GARNET_APPLE_FENCE_PENDING = 1,
    GARNET_APPLE_FENCE_RETIRED_OK = 2,
    GARNET_APPLE_FENCE_RETIRED_ERR = 3,
    GARNET_APPLE_FENCE_RESERVED = 4,
};

struct garnet_apple_ctx;

struct garnet_apple_fence_entry {
    enum garnet_apple_fence_state state;
    uint64_t avdFence;
    struct garnet_apple_ctx *ownerCtx;
    uint64_t engineFence;
    bool isEncode;
    uint32_t *encodeRingDst;
    uint32_t encodeRingBytes;
    uint32_t *encodeFeedbackBitsDst;
};

struct garnet_apple_vt_dev {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    struct garnet_vt_shared_device *decodeShared;
    struct garnet_vt_shared_device *encodeShared;
    uint32_t decodeRefs;
    uint32_t encodeRefs;
    uint64_t nextAvdFence;
    struct garnet_apple_fence_entry fences[GARNET_VT_FENCE_TABLE_SLOTS];
};

struct garnet_apple_ctx {
    struct garnet_avd_headers headers;
    struct garnet_va_gva_context_desc desc;
    struct garnet_apple_vt_dev *dev;
    pthread_mutex_t engineLock;
    struct garnet_vt_decode_engine *decodeEngine;
    struct garnet_vt_encode_engine *encodeEngine;
    struct garnet_vt_device *encodeDevice;
    bool encodeStarted;
    uint32_t queryInFlight;
    bool destroying;
    bool holdsDecodeRef;
    bool holdsEncodeRef;
};

static struct garnet_vt_surface_ops garnet_apple_iosurface_ops(void) {
    struct garnet_vt_surface_ops ops = {
        .retain = garnet_vt_retain_iosurface,
        .release = garnet_vt_release_iosurface,
        .lockSurface = garnet_vt_lock_iosurface,
        .unlockSurface = garnet_vt_unlock_iosurface,
    };
    return ops;
}

static void garnet_apple_fill_neutral_black(IOSurfaceRef surface,
                                            const struct garnet_vt_surface *vtSurf,
                                            bool fullRange) {
    if (!surface || !vtSurf) return;
    const bool is10Bit =
        (vtSurf->layout.format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16);
    uint8_t *base = (uint8_t *)garnet_vt_lock_iosurface(surface, false);
    if (!base) return;
    const struct garnet_avd_black_fill_geometry geom = {
        .width = vtSurf->layout.width,
        .height = vtSurf->layout.height,
        .planeOffset = { vtSurf->layout.offset[0], vtSurf->layout.offset[1] },
        .planePitch = { vtSurf->layout.pitch[0], vtSurf->layout.pitch[1] },
        .backingBytes = vtSurf->layout.bytes,
        .is10Bit = is10Bit,
        .fullRange = fullRange,
    };
    (void)garnet_avd_fill_neutral_black(base, &geom);
    garnet_vt_unlock_iosurface(surface, false);
}

#ifdef GARNET_VA_GVA_WITH_VT
static IOSurfaceRef resolve_iosurface_target(uint32_t surfaceId, void *surfaceRef, bool *outOwned);
#endif

static void garnet_apple_notify_decode_failure(void *userCtx,
                                               void *devPtr,
                                               enum garnet_avd_route route,
                                               const void *codecParams,
                                               const struct garnet_avd_command *chainedOutputCmd,
                                               uint32_t width,
                                               uint32_t height,
                                               uint32_t dstFourCC) {
    (void)userCtx;
    (void)codecParams;
    (void)width;
    (void)height;
#ifdef GARNET_VA_GVA_WITH_VT
    if (!devPtr) return;
    if (route != GARNET_AVD_ROUTE_H264_DECODE && route != GARNET_AVD_ROUTE_HEVC_DECODE) return;
    if (!chainedOutputCmd || !chainedOutputCmd->codecParams) return;
    void *outSurfRef = NULL;
    if (!garnet_avd_safe_read_at(chainedOutputCmd->codecParams,
                                 GARNET_AVD_PP_OUT_SURFACE_OFF,
                                 &outSurfRef,
                                 sizeof(outSurfRef)) || !outSurfRef) {
        return;
    }
    (void)codecParams;
    (void)width;
    (void)height;
    uintptr_t probeWord = 0u;
    if (!garnet_avd_safe_read(outSurfRef, &probeWord, sizeof(probeWord))) return;
    IOSurfaceRef surface = resolve_iosurface_target(0u, outSurfRef, &(bool){ false });
    if (!surface) return;
    struct garnet_vt_surface vtSurf;
    memset(&vtSurf, 0, sizeof(vtSurf));
    const bool fullRange = (dstFourCC == GARNET_AVD_FOURCC_420F ||
                            dstFourCC == GARNET_AVD_FOURCC_XF20);
    if (garnet_vt_describe_iosurface(surface, &vtSurf)) {
        /* A missing codecParams/bitstream decode leaves the destination frame black. */
        garnet_apple_fill_neutral_black(surface, &vtSurf, fullRange);
    }
    CFRelease(surface);
#else
    (void)devPtr;
    (void)route;
    (void)chainedOutputCmd;
    (void)dstFourCC;
#endif
}

static int32_t vt_dev_retain_decode_locked(struct garnet_apple_vt_dev *dev,
                                           struct garnet_vt_device **outDevice) {
    bool newlyAcquired = false;
    if (!dev->decodeShared) {
        VkResult vr = garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_DECODE_BIT_KHR,
                                                      true,
                                                      NULL,
                                                      NULL,
                                                      &dev->decodeShared);
        if (vr != VK_SUCCESS || !dev->decodeShared) return GARNET_AVD_ERR_CONTEXT_FAIL;
        newlyAcquired = true;
    }
    struct garnet_vt_device *vtDev = garnet_vt_shared_device_get(dev->decodeShared);
    if (!vtDev) {
        if (newlyAcquired) {
            garnet_vt_release_shared_device(dev->decodeShared);
            dev->decodeShared = NULL;
        }
        return GARNET_AVD_ERR_CONTEXT_FAIL;
    }
    dev->decodeRefs++;
    *outDevice = vtDev;
    return GARNET_AVD_OK;
}

static void vt_dev_release_decode_locked(struct garnet_apple_vt_dev *dev) {
    if (dev->decodeRefs > 0u) {
        dev->decodeRefs--;
        if (dev->decodeRefs == 0u && dev->decodeShared) {
            garnet_vt_release_shared_device(dev->decodeShared);
            dev->decodeShared = NULL;
        }
    }
}

static int32_t vt_dev_retain_encode_locked(struct garnet_apple_vt_dev *dev,
                                           struct garnet_vt_device **outDevice) {
    bool newlyAcquired = false;
    if (!dev->encodeShared) {
        VkResult vr = garnet_vt_acquire_shared_device(VK_QUEUE_VIDEO_ENCODE_BIT_KHR,
                                                      true,
                                                      NULL,
                                                      NULL,
                                                      &dev->encodeShared);
        if (vr != VK_SUCCESS || !dev->encodeShared) return GARNET_AVD_ERR_CONTEXT_FAIL;
        newlyAcquired = true;
    }
    struct garnet_vt_device *vtDev = garnet_vt_shared_device_get(dev->encodeShared);
    if (!vtDev) {
        if (newlyAcquired) {
            garnet_vt_release_shared_device(dev->encodeShared);
            dev->encodeShared = NULL;
        }
        return GARNET_AVD_ERR_CONTEXT_FAIL;
    }
    dev->encodeRefs++;
    *outDevice = vtDev;
    return GARNET_AVD_OK;
}

static void vt_dev_release_encode_locked(struct garnet_apple_vt_dev *dev) {
    if (dev->encodeRefs > 0u) {
        dev->encodeRefs--;
        if (dev->encodeRefs == 0u && dev->encodeShared) {
            garnet_vt_release_shared_device(dev->encodeShared);
            dev->encodeShared = NULL;
        }
    }
}

static void vt_dev_sweep_retired_fences_locked(struct garnet_apple_vt_dev *dev) {
    for (uint32_t i = 0u; i < GARNET_VT_FENCE_TABLE_SLOTS; ++i) {
        if ((dev->fences[i].state == GARNET_APPLE_FENCE_RETIRED_OK ||
             dev->fences[i].state == GARNET_APPLE_FENCE_RETIRED_ERR) &&
            dev->fences[i].ownerCtx == NULL) {
            memset(&dev->fences[i], 0, sizeof(dev->fences[i]));
            dev->fences[i].state = GARNET_APPLE_FENCE_FREE;
        }
    }
}

static struct garnet_apple_fence_entry *vt_dev_alloc_fence_locked(struct garnet_apple_vt_dev *dev,
                                                                  uint64_t *outAvdFence) {
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t i = 0u; i < GARNET_VT_FENCE_TABLE_SLOTS; ++i) {
            if (dev->fences[i].state == GARNET_APPLE_FENCE_FREE) {
                dev->nextAvdFence++;
                if (dev->nextAvdFence == 0ull) dev->nextAvdFence = 1ull;
                *outAvdFence = dev->nextAvdFence;
                memset(&dev->fences[i], 0, sizeof(dev->fences[i]));
                dev->fences[i].avdFence = *outAvdFence;
                return &dev->fences[i];
            }
        }
        if (pass == 0) {
            vt_dev_sweep_retired_fences_locked(dev);
        }
    }
    return NULL;
}

static void vt_dev_free_fence_locked(struct garnet_apple_vt_dev *dev, uint64_t avdFence) {
    if (avdFence == 0ull) return;
    for (uint32_t i = 0u; i < GARNET_VT_FENCE_TABLE_SLOTS; ++i) {
        if (dev->fences[i].state != GARNET_APPLE_FENCE_FREE &&
            dev->fences[i].avdFence == avdFence) {
            memset(&dev->fences[i], 0, sizeof(dev->fences[i]));
            dev->fences[i].state = GARNET_APPLE_FENCE_FREE;
            return;
        }
    }
}

static struct garnet_apple_fence_entry *vt_dev_find_fence_locked(struct garnet_apple_vt_dev *dev,
                                                                 uint64_t avdFence) {
    if (avdFence == 0ull) return NULL;
    for (uint32_t i = 0u; i < GARNET_VT_FENCE_TABLE_SLOTS; ++i) {
        if (dev->fences[i].state != GARNET_APPLE_FENCE_FREE &&
            dev->fences[i].avdFence == avdFence) {
            return &dev->fences[i];
        }
    }
    return NULL;
}

static IOSurfaceRef resolve_iosurface_target(uint32_t surfaceId, void *surfaceRef, bool *outOwned) {
    *outOwned = false;
    if (surfaceRef) {
        uintptr_t probeWord = 0u;
        if (!garnet_avd_safe_read(surfaceRef, &probeWord, sizeof(probeWord))) {
            return NULL;
        }
        if (CFGetTypeID((CFTypeRef)surfaceRef) != IOSurfaceGetTypeID()) {
            return NULL;
        }
        CFRetain((CFTypeRef)surfaceRef);
        *outOwned = true;
        return (IOSurfaceRef)surfaceRef;
    }
    if (surfaceId != 0u) {
        IOSurfaceRef surf = IOSurfaceLookup(surfaceId);
        if (surf) *outOwned = true;
        return surf;
    }
    return NULL;
}

static void garnet_va_gva_register_xpc_vt(void) {
    const char *prog = getprogname();
    if (!prog) return;
    if (strncmp(prog, "VTDecoderXPCSer", 15u) == 0) {
        (void)garnet_vt_register_decoders_v1();
    } else if (strncmp(prog, "VTEncoderXPCSer", 15u) == 0) {
        (void)garnet_vt_register_encoders_v1();
    }
}
#endif /* GARNET_VA_GVA_WITH_VT */

static bool garnet_apple_read_u32_prop(io_service_t svc, CFStringRef key, uint32_t *out) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, key, kCFAllocatorDefault, 0);
    if (!prop) return false;
    bool ok = false;
    if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
        int32_t v = 0;
        if (CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt32Type, &v)) {
            *out = (uint32_t)v;
            ok = true;
        }
    } else if (CFGetTypeID(prop) == CFDataGetTypeID() &&
               CFDataGetLength((CFDataRef)prop) >= (CFIndex)sizeof(uint32_t)) {
        uint32_t v = 0;
        CFDataGetBytes((CFDataRef)prop, CFRangeMake(0, (CFIndex)sizeof(uint32_t)), (UInt8 *)&v);
        *out = v;
        ok = true;
    }
    CFRelease(prop);
    return ok;
}

static bool garnet_apple_probe_kernel(io_service_t svc, struct garnet_gva_probe_state *st) {
    if (geteuid() < GARNET_VT_APP_MIN_EUID) return false;

    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = KERN_FAILURE;
    for (int tries = 0;; ++tries) {
        kr = IOServiceOpen(svc, mach_task_self(), GM_GRNT_MAGIC, &conn);
        if (!garnet_vt_probe_retry((uint32_t)kr, tries)) break;
        usleep(10000);
    }
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
        return false;
    }

    uint64_t helloIn[2] = { (uint64_t)GARNET_NATIVE_ABI_VERSION, GM_GRNT_HELLO_MINOR_CAP };
    uint64_t helloOut[4] = { 0, 0, 0, 0 };
    uint32_t helloOutCnt = 4u;
    kr = IOConnectCallScalarMethod(conn, GM_GRNT_SEL_HELLO,
                                   helloIn, 2u, helloOut, &helloOutCnt);
    if (kr != KERN_SUCCESS && GARNET_NATIVE_ABI_VERSION > 1u) {
        helloIn[0] = 1ull;
        helloOutCnt = 4u;
        memset(helloOut, 0, sizeof(helloOut));
        kr = IOConnectCallScalarMethod(conn, GM_GRNT_SEL_HELLO,
                                       helloIn, 2u, helloOut, &helloOutCnt);
    }
    if (kr != KERN_SUCCESS) {
        IOServiceClose(conn);
        return false;
    }

    struct rdna4n_info info;
    memset(&info, 0, sizeof(info));
    size_t infoLen = sizeof(info);
    kr = IOConnectCallStructMethod(conn, GM_GRNT_SEL_QUERYINFO, NULL, 0, &info, &infoLen);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS || infoLen < GM_GRNT_QUERYINFO_BYTES) return false;

    uint32_t abiMajor = (uint32_t)(helloOut[0] & 0xFFFFu);
    if (info.abi_version > abiMajor) abiMajor = info.abi_version;
    uint32_t abiMinor = (uint32_t)(helloOut[0] >> 16);
    if (info.reserved[2] > abiMinor) abiMinor = info.reserved[2];

    st->infoFlags = info.flags;
    st->abiMajor = abiMajor;
    st->abiMinor = garnet_vt_effective_abi_minor(abiMajor, abiMinor);
    st->budgetFlags = info.reserved[RDNA4N_INFO_R_BUDGET_FLAGS];
    return true;
}

static bool garnet_apple_probe(void *userCtx,
                               uint32_t service,
                               struct garnet_gva_probe_state *outState,
                               uint32_t *outRendererId,
                               bool *outAllowEncode) {
    (void)userCtx;
    if (!outState || !outRendererId || !outAllowEncode || service == IO_OBJECT_NULL) return false;
    memset(outState, 0, sizeof(*outState));
    *outRendererId = 0u;
    *outAllowEncode = false;

#ifdef GARNET_VA_GVA_WITH_VT
    /* Idempotent registration when AppleGVA connects inside VideoToolbox's XPC services.
     * Do this before the probe's kernel checks so a sandboxed decoder service still
     * gains the rating-1000 decoders even when AppleGVA cannot use the bridge. */
    garnet_va_gva_register_xpc_vt();
#endif

    char verBuf[64];
    size_t verLen = sizeof(verBuf) - 1u;
    memset(verBuf, 0, sizeof(verBuf));
    if (sysctlbyname("kern.osproductversion", verBuf, &verLen, NULL, 0) != 0) return false;
    verBuf[sizeof(verBuf) - 1u] = '\0';
    outState->os = garnet_gva_parse_os_version(verBuf);

    const char *noVt = getenv("GARNET_NO_VT");
    outState->vtDisabled = (noVt && strcmp(noVt, "1") == 0);

    CFTypeRef bundleName = IORegistryEntryCreateCFProperty((io_service_t)service,
                                                           CFSTR("IODVDBundleName"),
                                                           kCFAllocatorDefault, 0);
    if (!bundleName) return false;
    bool bundleMatch = (CFGetTypeID(bundleName) == CFStringGetTypeID() &&
                        CFStringCompare((CFStringRef)bundleName, CFSTR("GarnetVADriver"), 0) == kCFCompareEqualTo);
    CFRelease(bundleName);
    if (!bundleMatch) return false;

    uint32_t rendererId = 0u;
    if (!garnet_apple_read_u32_prop((io_service_t)service, CFSTR("IOVARendererID"), &rendererId)) {
        return false;
    }

    if (!garnet_apple_probe_kernel((io_service_t)service, outState)) return false;

    outState->gvaOptIn = true;
    outState->bundleVerified = true;
    outState->resolvedSymbols = GARNET_GVA_SYM_REQUIRED_DECODE;
    outState->expectedStructBytes = GARNET_AVD_ACCELERATOR_BYTES;
    outState->observedStructBytes = sizeof(struct garnet_avd_accelerator);
    *outRendererId = rendererId;

    CFTypeRef encProp = IORegistryEntryCreateCFProperty((io_service_t)service,
                                                        CFSTR("IOGVAHEVCEncode"),
                                                        kCFAllocatorDefault, 0);
    if (encProp) {
        if (CFGetTypeID(encProp) == CFStringGetTypeID()) {
            *outAllowEncode = CFStringGetIntValue((CFStringRef)encProp) > 0;
        } else if (CFGetTypeID(encProp) == CFBooleanGetTypeID()) {
            *outAllowEncode = CFBooleanGetValue((CFBooleanRef)encProp);
        } else if (CFGetTypeID(encProp) == CFNumberGetTypeID()) {
            int32_t v = 0;
            *outAllowEncode = CFNumberGetValue((CFNumberRef)encProp, kCFNumberSInt32Type, &v) && v != 0;
        }
        CFRelease(encProp);
    }
    if (!*outAllowEncode) {
        CFTypeRef h264EncCaps = IORegistryEntryCreateCFProperty((io_service_t)service,
                                                                CFSTR("IOGVAH264EncodeCapabilities"),
                                                                kCFAllocatorDefault, 0);
        if (h264EncCaps) {
            *outAllowEncode = (CFGetTypeID(h264EncCaps) == CFDictionaryGetTypeID());
            CFRelease(h264EncCaps);
        }
    }
    return true;
}

static int32_t garnet_apple_open_device(void *userCtx, uint32_t service, void **outDev) {
    (void)userCtx;
    (void)service;
#ifdef GARNET_VA_GVA_WITH_VT
    struct garnet_apple_vt_dev *dev =
        (struct garnet_apple_vt_dev *)calloc(1, sizeof(*dev));
    if (!dev) return GARNET_AVD_ERR_ALLOC;
    if (pthread_mutex_init(&dev->lock, NULL) != 0) {
        free(dev);
        return GARNET_AVD_ERR_ALLOC;
    }
    if (pthread_cond_init(&dev->cond, NULL) != 0) {
        pthread_mutex_destroy(&dev->lock);
        free(dev);
        return GARNET_AVD_ERR_ALLOC;
    }
    *outDev = dev;
    return GARNET_AVD_OK;
#else
    *outDev = NULL;
    return GARNET_AVD_ERR_UNSUPPORTED;
#endif
}

static void garnet_apple_close_device(void *userCtx, void *devPtr) {
    (void)userCtx;
#ifdef GARNET_VA_GVA_WITH_VT
    struct garnet_apple_vt_dev *dev = (struct garnet_apple_vt_dev *)devPtr;
    if (!dev) return;
    pthread_mutex_lock(&dev->lock);
    if (dev->decodeShared) {
        garnet_vt_release_shared_device(dev->decodeShared);
        dev->decodeShared = NULL;
    }
    if (dev->encodeShared) {
        garnet_vt_release_shared_device(dev->encodeShared);
        dev->encodeShared = NULL;
    }
    dev->decodeRefs = 0u;
    dev->encodeRefs = 0u;
    pthread_mutex_unlock(&dev->lock);
    pthread_cond_destroy(&dev->cond);
    pthread_mutex_destroy(&dev->lock);
    free(dev);
#else
    (void)devPtr;
#endif
}

static VkResult create_encode_engine(struct garnet_vt_device *vtDev,
                                     const struct garnet_va_gva_context_desc *desc,
                                     uint32_t profileIdc,
                                     struct garnet_vt_encode_engine **out) {
    struct garnet_vt_encode_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.fourcc = (desc->route == GARNET_AVD_ROUTE_H264_ENCODE)
                     ? GARNET_VT_FOURCC_AVC1
                     : GARNET_VT_FOURCC_HVC1;
    cfg.width = desc->width;
    cfg.height = desc->height;
    cfg.bitDepth = desc->bitDepth;
    cfg.inputFormat = (desc->bitDepth == 10u)
                          ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16
                          : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    cfg.fullRange = (desc->srcFourCC == GARNET_AVD_FOURCC_420F ||
                     desc->srcFourCC == GARNET_AVD_FOURCC_XF20);
    cfg.fpsNumerator = 30u;
    cfg.fpsDenominator = 1u;
    cfg.qp = 26;
    cfg.h264Profile = profileIdc == 66u   ? STD_VIDEO_H264_PROFILE_IDC_BASELINE
                      : profileIdc == 77u ? STD_VIDEO_H264_PROFILE_IDC_MAIN
                                          : STD_VIDEO_H264_PROFILE_IDC_HIGH;
    cfg.color.fullRange = cfg.fullRange;
    cfg.surfaceOps = garnet_apple_iosurface_ops();
    /* AppleGVA takes its parameter sets from the stream, and reads the H.264 output buffer as a ring. */
    cfg.inBandParameterSets = true;
    cfg.ringBitstream = desc->route == GARNET_AVD_ROUTE_H264_ENCODE;
    return garnet_vt_encode_engine_create(vtDev, &cfg, out);
}

static int32_t garnet_apple_create_context(void *userCtx,
                                           void *devPtr,
                                           const struct garnet_va_gva_context_desc *desc,
                                           void **outCtx) {
    (void)userCtx;
    if (!desc || !outCtx) return GARNET_AVD_ERR_INVALID_ARG;
#ifdef GARNET_VA_GVA_WITH_VT
    struct garnet_apple_vt_dev *dev = (struct garnet_apple_vt_dev *)devPtr;
    if (!dev) return GARNET_AVD_ERR_CONTEXT_FAIL;

    struct garnet_apple_ctx *ctx = (struct garnet_apple_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) return GARNET_AVD_ERR_ALLOC;
    if (pthread_mutex_init(&ctx->engineLock, NULL) != 0) {
        free(ctx);
        return GARNET_AVD_ERR_ALLOC;
    }
    ctx->desc = *desc;
    ctx->dev = dev;

    if (desc->route == GARNET_AVD_ROUTE_H264_DECODE ||
        desc->route == GARNET_AVD_ROUTE_HEVC_DECODE) {
        struct garnet_vt_device *vtDev = NULL;
        pthread_mutex_lock(&dev->lock);
        const int32_t rc = vt_dev_retain_decode_locked(dev, &vtDev);
        pthread_mutex_unlock(&dev->lock);
        if (rc == GARNET_AVD_OK && vtDev != NULL) {
            ctx->holdsDecodeRef = true;
        }

        struct garnet_vt_decode_config cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.fourcc = (desc->route == GARNET_AVD_ROUTE_H264_DECODE)
                         ? GARNET_VT_FOURCC_AVC1
                         : GARNET_VT_FOURCC_HVC1;
        cfg.width = desc->width;
        cfg.height = desc->height;
        cfg.bitDepth = desc->bitDepth;
        cfg.fullRange = (desc->dstFourCC == GARNET_AVD_FOURCC_420F ||
                         desc->dstFourCC == GARNET_AVD_FOURCC_XF20);
        cfg.surfaceOps = garnet_apple_iosurface_ops();
        const VkResult vr = garnet_vt_decode_engine_create(vtDev, &cfg, &ctx->decodeEngine);
        if (vr != VK_SUCCESS || !ctx->decodeEngine) {
            if (ctx->holdsDecodeRef) {
                pthread_mutex_lock(&dev->lock);
                vt_dev_release_decode_locked(dev);
                pthread_mutex_unlock(&dev->lock);
            }
            pthread_mutex_destroy(&ctx->engineLock);
            free(ctx);
            return GARNET_AVD_ERR_CONTEXT_FAIL;
        }
    } else if (desc->route == GARNET_AVD_ROUTE_H264_ENCODE ||
               desc->route == GARNET_AVD_ROUTE_HEVC_ENCODE) {
        struct garnet_vt_device *vtDev = NULL;
        pthread_mutex_lock(&dev->lock);
        const int32_t rc = vt_dev_retain_encode_locked(dev, &vtDev);
        pthread_mutex_unlock(&dev->lock);
        if (rc == GARNET_AVD_OK && vtDev != NULL) {
            ctx->holdsEncodeRef = true;
        }
        ctx->encodeDevice = vtDev;

        const VkResult vr = create_encode_engine(vtDev, desc, 0u, &ctx->encodeEngine);
        if (vr != VK_SUCCESS || !ctx->encodeEngine) {
            if (ctx->holdsEncodeRef) {
                pthread_mutex_lock(&dev->lock);
                vt_dev_release_encode_locked(dev);
                pthread_mutex_unlock(&dev->lock);
            }
            pthread_mutex_destroy(&ctx->engineLock);
            free(ctx);
            return GARNET_AVD_ERR_CONTEXT_FAIL;
        }
    }

    *outCtx = ctx;
    return GARNET_AVD_OK;
#else
    (void)devPtr;
    *outCtx = NULL;
    return GARNET_AVD_ERR_UNSUPPORTED;
#endif
}

static void garnet_apple_destroy_context(void *userCtx, void *devPtr, void *ctxPtr) {
    (void)userCtx;
#ifdef GARNET_VA_GVA_WITH_VT
    struct garnet_apple_vt_dev *dev = (struct garnet_apple_vt_dev *)devPtr;
    struct garnet_apple_ctx *ctx = (struct garnet_apple_ctx *)ctxPtr;
    if (!ctx) return;

    /* Mark destroying and wait for active fence queries before touching the engine. */
    if (dev) {
        pthread_mutex_lock(&dev->lock);
        ctx->destroying = true;
        while (ctx->queryInFlight > 0u) {
            pthread_cond_wait(&dev->cond, &dev->lock);
        }
        pthread_mutex_unlock(&dev->lock);
    }

    VkResult flushRes = VK_SUCCESS;
    pthread_mutex_lock(&ctx->engineLock);
    if (ctx->decodeEngine) {
        flushRes = garnet_vt_decode_engine_flush(ctx->decodeEngine, GARNET_VT_WAIT_TIMEOUT_NS);
        garnet_vt_decode_engine_destroy(ctx->decodeEngine);
        ctx->decodeEngine = NULL;
    }
    if (ctx->encodeEngine) {
        flushRes = garnet_vt_encode_engine_flush(ctx->encodeEngine, GARNET_VT_WAIT_TIMEOUT_NS);
        garnet_vt_encode_engine_destroy(ctx->encodeEngine);
        ctx->encodeEngine = NULL;
    }
    pthread_mutex_unlock(&ctx->engineLock);

    if (dev) {
        pthread_mutex_lock(&dev->lock);
        for (uint32_t i = 0u; i < GARNET_VT_FENCE_TABLE_SLOTS; ++i) {
            if (dev->fences[i].state == GARNET_APPLE_FENCE_PENDING &&
                dev->fences[i].ownerCtx == ctx) {
                dev->fences[i].ownerCtx = NULL;
                dev->fences[i].state = (flushRes == VK_SUCCESS)
                                           ? GARNET_APPLE_FENCE_RETIRED_OK
                                           : GARNET_APPLE_FENCE_RETIRED_ERR;
            }
        }
        if (ctx->holdsDecodeRef) vt_dev_release_decode_locked(dev);
        if (ctx->holdsEncodeRef) vt_dev_release_encode_locked(dev);
        pthread_cond_broadcast(&dev->cond);
        pthread_mutex_unlock(&dev->lock);
    }
    pthread_mutex_destroy(&ctx->engineLock);
    free(ctx);
#else
    (void)devPtr;
    free(ctxPtr);
#endif
}

static int32_t garnet_apple_submit_command(void *userCtx,
                                           void *devPtr,
                                           const struct garnet_va_gva_submit_desc *desc,
                                           uint64_t *outFence) {
    (void)userCtx;
    if (outFence) *outFence = 0ull;
#ifdef GARNET_VA_GVA_WITH_VT
    struct garnet_apple_vt_dev *dev = (struct garnet_apple_vt_dev *)devPtr;
    if (!dev || !desc || !outFence) return GARNET_AVD_ERR_INVALID_ARG;

    const char *probeLog = getenv("GARNET_GVA_PROBE_LOG");
    if (probeLog && strcmp(probeLog, "1") == 0) {
        fprintf(stderr,
                "garnet-va-gva: submit route=%u hasPool=%u poolType=0x%x poolIdx=%u "
                "bsBytes=%u outSurf=%p(0x%x) inSurf=%p(0x%x) slices=%u\n",
                (unsigned)desc->route,
                desc->hasPoolRef ? 1u : 0u,
                desc->poolType,
                desc->poolIndex,
                desc->bitstreamBytes,
                desc->outputSurfaceRef,
                desc->outputSurfaceId,
                desc->inputSurfaceRef,
                desc->inputSurfaceId,
                desc->sliceCount);
    }

    struct garnet_apple_ctx *ctx = (struct garnet_apple_ctx *)desc->backendContext;
    if (!ctx) return GARNET_AVD_ERR_INVALID_ARG;

    /* Chained AVC output is written by decode. A separate conversion needs its own implementation. */
    if (desc->route == GARNET_AVD_ROUTE_NV12_POSTPROC) return GARNET_AVD_ERR_UNSUPPORTED;

    if (desc->route == GARNET_AVD_ROUTE_H264_DECODE ||
        desc->route == GARNET_AVD_ROUTE_HEVC_DECODE) {
        if (!ctx->decodeEngine || !desc->bitstreamData || desc->bitstreamBytes == 0u) {
            const bool fullRange = (desc->outputSurfaceRef || desc->outputSurfaceId != 0u) &&
                                   (ctx->desc.dstFourCC == GARNET_AVD_FOURCC_420F ||
                                    ctx->desc.dstFourCC == GARNET_AVD_FOURCC_XF20);
            if (desc->outputSurfaceRef || desc->outputSurfaceId != 0u) {
                bool ownsFailSurface = false;
                IOSurfaceRef failSurface = resolve_iosurface_target(desc->outputSurfaceId,
                                                                    desc->outputSurfaceRef,
                                                                    &ownsFailSurface);
                if (failSurface) {
                    struct garnet_vt_surface failVt;
                    memset(&failVt, 0, sizeof(failVt));
                    if (garnet_vt_describe_iosurface(failSurface, &failVt)) {
                        garnet_apple_fill_neutral_black(failSurface, &failVt, fullRange);
                    }
                    CFRelease(failSurface);
                }
            }
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
        const bool fullRange = (ctx->desc.dstFourCC == GARNET_AVD_FOURCC_420F ||
                                ctx->desc.dstFourCC == GARNET_AVD_FOURCC_XF20);
        bool ownsSurface = false;
        IOSurfaceRef surface = resolve_iosurface_target(desc->outputSurfaceId,
                                                        desc->outputSurfaceRef,
                                                        &ownsSurface);
        if (!surface) return GARNET_AVD_ERR_UNSUPPORTED;

        struct garnet_vt_surface vtSurf;
        memset(&vtSurf, 0, sizeof(vtSurf));
        if (!garnet_vt_describe_iosurface(surface, &vtSurf)) {
            if (ownsSurface) CFRelease(surface);
            return GARNET_AVD_ERR_BAD_FORMAT;
        }

        const uint32_t tileW = (desc->picWidth > 0u) ? desc->picWidth : ctx->desc.width;
        const uint32_t tileH = (desc->picHeight > 0u) ? desc->picHeight : ctx->desc.height;
        if (desc->tileOffsetX != 0u || desc->tileOffsetY != 0u ||
            tileW < vtSurf.layout.width || tileH < vtSurf.layout.height) {
            if (desc->tileOffsetX >= vtSurf.layout.width ||
                desc->tileOffsetY >= vtSurf.layout.height) {
                garnet_apple_fill_neutral_black(surface, &vtSurf, fullRange);
                if (ownsSurface) CFRelease(surface);
                return GARNET_AVD_ERR_BAD_FORMAT;
            }
            const uint32_t remW = vtSurf.layout.width - desc->tileOffsetX;
            const uint32_t remH = vtSurf.layout.height - desc->tileOffsetY;
            const uint32_t copyW = (tileW < remW) ? tileW : remW;
            const uint32_t copyH = (tileH < remH) ? tileH : remH;
            const bool is10Bit =
                (vtSurf.layout.format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16);
            uint64_t subOffsets[2] = { 0ull, 0ull };
            if (!garnet_avd_compute_tile_plane_offsets(vtSurf.layout.width,
                                                       vtSurf.layout.height,
                                                       vtSurf.layout.bytes,
                                                       vtSurf.layout.offset,
                                                       vtSurf.layout.pitch,
                                                       is10Bit,
                                                       desc->tileOffsetX,
                                                       desc->tileOffsetY,
                                                       copyW,
                                                       copyH,
                                                       subOffsets)) {
                garnet_apple_fill_neutral_black(surface, &vtSurf, fullRange);
                if (ownsSurface) CFRelease(surface);
                return GARNET_AVD_ERR_BAD_FORMAT;
            }
            vtSurf.layout.offset[0] = subOffsets[0];
            vtSurf.layout.offset[1] = subOffsets[1];
            vtSurf.layout.width = copyW;
            vtSurf.layout.height = copyH;
        }

        struct garnet_vt_decode_submit req;
        memset(&req, 0, sizeof(req));
        req.bitstream = (const uint8_t *)desc->bitstreamData;
        req.bitstreamBytes = desc->bitstreamBytes;
        req.outputSurface = &vtSurf;

        /* Pre-reserve a fence slot before submitting to VCN so slot exhaustion never orphans GPU work. */
        pthread_mutex_lock(&dev->lock);
        uint64_t avdFence = 0ull;
        struct garnet_apple_fence_entry *fe = vt_dev_alloc_fence_locked(dev, &avdFence);
        if (!fe) {
            pthread_mutex_unlock(&dev->lock);
            garnet_apple_fill_neutral_black(surface, &vtSurf, fullRange);
            if (ownsSurface) CFRelease(surface);
            return GARNET_AVD_ERR_UNAVAILABLE;
        }
        fe->state = GARNET_APPLE_FENCE_RESERVED;
        fe->ownerCtx = ctx;
        pthread_mutex_unlock(&dev->lock);

        uint64_t engineFence = 0ull;
        pthread_mutex_lock(&ctx->engineLock);
        VkResult vr = VK_SUCCESS;
        struct garnet_avd_headers headers;
        memset(&headers, 0, sizeof(headers));
        uint8_t *accessUnit = NULL;
        bool sessionReset = false;
        if (desc->codecParams) {
            const bool valid = desc->route == GARNET_AVD_ROUTE_HEVC_DECODE
                ? garnet_avd_hevc_headers(desc->codecParams, tileW, tileH, ctx->desc.bitDepth, &headers)
                : garnet_avd_avc_headers(desc->codecParams, tileW, tileH, &headers);
            if (!valid) {
                vr = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
            } else {
                const size_t bytes = headers.length[0] + headers.length[1] + headers.length[2];
                const bool headersEmpty = (ctx->headers.length[0] == 0u);
                const bool headersChanged = !headersEmpty &&
                    (memcmp(headers.length, ctx->headers.length, sizeof(headers.length)) ||
                     memcmp(headers.bytes, ctx->headers.bytes, bytes));
                if (headersEmpty) {
                    accessUnit = malloc(bytes + desc->bitstreamBytes);
                    if (!accessUnit) vr = VK_ERROR_OUT_OF_HOST_MEMORY;
                    else {
                        memcpy(accessUnit, headers.bytes, bytes);
                        memcpy(accessUnit + bytes, desc->bitstreamData, desc->bitstreamBytes);
                        req.bitstream = accessUnit;
                        req.bitstreamBytes = bytes + desc->bitstreamBytes;
                    }
                } else if (headersChanged) {
                    if (tileW != ctx->desc.width || tileH != ctx->desc.height) {
                        vr = VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR;
                    } else {
                        vr = garnet_vt_decode_engine_reset_session(ctx->decodeEngine);
                        if (vr == VK_SUCCESS) {
                            sessionReset = true;
                            memset(&ctx->headers, 0, sizeof(ctx->headers));
                            accessUnit = malloc(bytes + desc->bitstreamBytes);
                            if (!accessUnit) vr = VK_ERROR_OUT_OF_HOST_MEMORY;
                            else {
                                memcpy(accessUnit, headers.bytes, bytes);
                                memcpy(accessUnit + bytes, desc->bitstreamData, desc->bitstreamBytes);
                                req.bitstream = accessUnit;
                                req.bitstreamBytes = bytes + desc->bitstreamBytes;
                            }
                        }
                    }
                }
            }
        }
        if (vr == VK_SUCCESS) vr = garnet_vt_decode_engine_submit(ctx->decodeEngine, &req, &engineFence);
        if (vr == VK_SUCCESS && accessUnit) {
            memcpy(ctx->headers.length, headers.length, sizeof(ctx->headers.length));
            memcpy(ctx->headers.bytes, headers.bytes, sizeof(ctx->headers.bytes));
        }
        if (vr != VK_SUCCESS) {
            if (sessionReset) {
                /* Session reset already released the DPB; retry next AU from fresh headers. */
                memset(&ctx->headers, 0, sizeof(ctx->headers));
            }
        }
        free(accessUnit);
        pthread_mutex_unlock(&ctx->engineLock);
        if (vr != VK_SUCCESS) {
            garnet_apple_fill_neutral_black(surface, &vtSurf, fullRange);
        }
        if (ownsSurface) CFRelease(surface);

        pthread_mutex_lock(&dev->lock);
        fe = vt_dev_find_fence_locked(dev, avdFence);
        if (vr != VK_SUCCESS) {
            vt_dev_free_fence_locked(dev, avdFence);
            pthread_mutex_unlock(&dev->lock);
            return GARNET_AVD_ERR_CONTEXT_FAIL;
        }
        if (!fe) {
            pthread_mutex_unlock(&dev->lock);
            return GARNET_AVD_ERR_UNAVAILABLE;
        }
        fe->state = GARNET_APPLE_FENCE_PENDING;
        fe->ownerCtx = ctx;
        fe->engineFence = engineFence;
        fe->isEncode = false;
        pthread_mutex_unlock(&dev->lock);
        *outFence = avdFence;
        return GARNET_AVD_OK;
    }

    if (desc->route == GARNET_AVD_ROUTE_H264_ENCODE ||
        desc->route == GARNET_AVD_ROUTE_HEVC_ENCODE) {
        if (!ctx->encodeEngine || !desc->encodeOutData || desc->encodeOutCapacity == 0u) {
            return GARNET_AVD_ERR_UNSUPPORTED;
        }
        bool ownsSurface = false;
        IOSurfaceRef surface = resolve_iosurface_target(desc->inputSurfaceId,
                                                        desc->inputSurfaceRef,
                                                        &ownsSurface);
        if (!surface) return GARNET_AVD_ERR_UNSUPPORTED;

        struct garnet_vt_surface vtSurf;
        memset(&vtSurf, 0, sizeof(vtSurf));
        if (!garnet_vt_describe_iosurface(surface, &vtSurf)) {
            if (ownsSurface) CFRelease(surface);
            return GARNET_AVD_ERR_BAD_FORMAT;
        }

        struct garnet_vt_encode_submit req;
        memset(&req, 0, sizeof(req));
        req.inputSurface = &vtSurf;
        req.forceKeyframe = desc->forceKeyframe;
        req.outBitstream = desc->encodeOutData;
        req.outBitstreamCapacity = desc->encodeOutCapacity;
        req.qp = (int32_t)desc->encodeQp;

        /* Pre-reserve a fence slot before submitting to VCN so slot exhaustion never orphans GPU work. */
        pthread_mutex_lock(&dev->lock);
        uint64_t avdFence = 0ull;
        struct garnet_apple_fence_entry *fe = vt_dev_alloc_fence_locked(dev, &avdFence);
        if (!fe) {
            pthread_mutex_unlock(&dev->lock);
            if (ownsSurface) CFRelease(surface);
            return GARNET_AVD_ERR_UNAVAILABLE;
        }
        fe->state = GARNET_APPLE_FENCE_RESERVED;
        fe->ownerCtx = ctx;
        pthread_mutex_unlock(&dev->lock);

        uint64_t engineFence = 0ull;
        VkResult vr = VK_SUCCESS;
        pthread_mutex_lock(&ctx->engineLock);
        /* The profile is only known from the first frame; the context was created for High. */
        if (!ctx->encodeStarted && (desc->encodeProfileIdc == 66u || desc->encodeProfileIdc == 77u)) {
            struct garnet_vt_encode_engine *engine = NULL;
            vr = create_encode_engine(ctx->encodeDevice, &ctx->desc, desc->encodeProfileIdc, &engine);
            if (vr == VK_SUCCESS) {
                garnet_vt_encode_engine_destroy(ctx->encodeEngine);
                ctx->encodeEngine = engine;
            }
        }
        if (vr == VK_SUCCESS) {
            ctx->encodeStarted = true;
            vr = garnet_vt_encode_engine_submit(ctx->encodeEngine, &req, &engineFence);
        }
        pthread_mutex_unlock(&ctx->engineLock);
        if (ownsSurface) CFRelease(surface);

        pthread_mutex_lock(&dev->lock);
        fe = vt_dev_find_fence_locked(dev, avdFence);
        if (vr != VK_SUCCESS) {
            vt_dev_free_fence_locked(dev, avdFence);
            pthread_mutex_unlock(&dev->lock);
            return GARNET_AVD_ERR_CONTEXT_FAIL;
        }
        if (!fe) {
            pthread_mutex_unlock(&dev->lock);
            return GARNET_AVD_ERR_UNAVAILABLE;
        }
        fe->state = GARNET_APPLE_FENCE_PENDING;
        fe->ownerCtx = ctx;
        fe->engineFence = engineFence;
        fe->isEncode = true;
        fe->encodeRingDst = desc->encodeRingDst;
        fe->encodeRingBytes = desc->encodeOutCapacity;
        fe->encodeFeedbackBitsDst = desc->encodeFeedbackBitsDst;
        pthread_mutex_unlock(&dev->lock);
        *outFence = avdFence;
        return GARNET_AVD_OK;
    }

    return GARNET_AVD_ERR_UNSUPPORTED;
#else
    (void)devPtr;
    (void)desc;
    return GARNET_AVD_ERR_UNSUPPORTED;
#endif
}

static int32_t garnet_apple_query_fence(void *userCtx,
                                        void *devPtr,
                                        uint64_t fence,
                                        bool wait,
                                        uint32_t *outStatus) {
    (void)userCtx;
    if (outStatus) *outStatus = GARNET_AVD_CMD_STATUS_FAILED;
#ifdef GARNET_VA_GVA_WITH_VT
    struct garnet_apple_vt_dev *dev = (struct garnet_apple_vt_dev *)devPtr;
    if (!dev || !outStatus || fence == 0ull) return GARNET_AVD_ERR_INVALID_ARG;

    pthread_mutex_lock(&dev->lock);
    struct garnet_apple_fence_entry *fe = vt_dev_find_fence_locked(dev, fence);
    while (fe && fe->state == GARNET_APPLE_FENCE_PENDING && fe->ownerCtx && fe->ownerCtx->destroying) {
        if (!wait) {
            pthread_mutex_unlock(&dev->lock);
            *outStatus = GARNET_AVD_CMD_STATUS_PENDING;
            return GARNET_AVD_OK;
        }
        pthread_cond_wait(&dev->cond, &dev->lock);
        fe = vt_dev_find_fence_locked(dev, fence);
    }
    if (!fe) {
        pthread_mutex_unlock(&dev->lock);
        return GARNET_AVD_ERR_INVALID_ARG;
    }
    if (fe->state == GARNET_APPLE_FENCE_RETIRED_OK) {
        fe->state = GARNET_APPLE_FENCE_FREE;
        pthread_mutex_unlock(&dev->lock);
        *outStatus = GARNET_AVD_CMD_STATUS_COMPLETE;
        return GARNET_AVD_OK;
    }
    if (fe->state == GARNET_APPLE_FENCE_RETIRED_ERR) {
        fe->state = GARNET_APPLE_FENCE_FREE;
        pthread_mutex_unlock(&dev->lock);
        *outStatus = GARNET_AVD_CMD_STATUS_FAILED;
        return GARNET_AVD_OK;
    }

    struct garnet_apple_ctx *ctx = fe->ownerCtx;
    const uint64_t engineFence = fe->engineFence;
    const bool isEncode = fe->isEncode;
    uint32_t *encRingDst = fe->encodeRingDst;
    const uint32_t encRingBytes = fe->encodeRingBytes;
    uint32_t *encFbBitsDst = fe->encodeFeedbackBitsDst;
    if (!ctx) {
        fe->state = GARNET_APPLE_FENCE_FREE;
        pthread_mutex_unlock(&dev->lock);
        *outStatus = GARNET_AVD_CMD_STATUS_FAILED;
        return GARNET_AVD_OK;
    }
    ctx->queryInFlight++;
    pthread_mutex_unlock(&dev->lock);

    const uint64_t timeoutNs = wait ? GARNET_VT_WAIT_TIMEOUT_NS : 0ull;
    enum garnet_vt_fence_status vtStatus = GARNET_VT_FENCE_ERROR;
    size_t encodedBytes = 0u;
    size_t encodedOffset = 0u;
    VkResult vr = VK_ERROR_DEVICE_LOST;
    pthread_mutex_lock(&ctx->engineLock);
    if (isEncode && ctx->encodeEngine) {
        vr = garnet_vt_encode_engine_query_fence(ctx->encodeEngine,
                                                 engineFence,
                                                 wait,
                                                 timeoutNs,
                                                 &vtStatus,
                                                 &encodedBytes,
                                                 &encodedOffset);
    } else if (!isEncode && ctx->decodeEngine) {
        vr = garnet_vt_decode_engine_query_fence(ctx->decodeEngine,
                                                 engineFence,
                                                 wait,
                                                 timeoutNs,
                                                 &vtStatus);
    }
    pthread_mutex_unlock(&ctx->engineLock);

    uint32_t avdStatus = GARNET_AVD_CMD_STATUS_FAILED;
    if (vr == VK_SUCCESS) {
        if (vtStatus == GARNET_VT_FENCE_COMPLETE) {
            avdStatus = GARNET_AVD_CMD_STATUS_COMPLETE;
            if (isEncode) {
                if (encRingDst && encRingBytes && encodedOffset < encRingBytes) {
                    const uint32_t ring[2] = {
                        (uint32_t)encodedOffset,
                        (uint32_t)((encodedOffset + encodedBytes) % encRingBytes),
                    };
                    (void)garnet_avd_safe_write(encRingDst, ring, sizeof(ring));
                }
                if (encFbBitsDst && encodedBytes <= (UINT32_MAX / 8u)) {
                    const uint32_t outBits32 = (uint32_t)(encodedBytes * 8u);
                    (void)garnet_avd_safe_write(encFbBitsDst, &outBits32, sizeof(outBits32));
                }
            }
        } else if (vtStatus == GARNET_VT_FENCE_PENDING) {
            avdStatus = GARNET_AVD_CMD_STATUS_PENDING;
        }
    }

    pthread_mutex_lock(&dev->lock);
    if (ctx->queryInFlight > 0u) {
        ctx->queryInFlight--;
        if (ctx->queryInFlight == 0u && ctx->destroying) {
            pthread_cond_broadcast(&dev->cond);
        }
    }
    if (avdStatus != GARNET_AVD_CMD_STATUS_PENDING) {
        struct garnet_apple_fence_entry *retire = vt_dev_find_fence_locked(dev, fence);
        if (retire) retire->state = GARNET_APPLE_FENCE_FREE;
    }
    pthread_mutex_unlock(&dev->lock);
    *outStatus = avdStatus;
    return GARNET_AVD_OK;
#else
    (void)devPtr;
    (void)fence;
    (void)wait;
    return GARNET_AVD_ERR_UNSUPPORTED;
#endif
}

static void garnet_apple_release_fence(void *userCtx, void *devPtr, uint64_t fence) {
    (void)userCtx;
#ifdef GARNET_VA_GVA_WITH_VT
    struct garnet_apple_vt_dev *dev = (struct garnet_apple_vt_dev *)devPtr;
    if (!dev || fence == 0ull) return;
    pthread_mutex_lock(&dev->lock);
    vt_dev_free_fence_locked(dev, fence);
    pthread_mutex_unlock(&dev->lock);
#else
    (void)devPtr;
    (void)fence;
#endif
}

struct garnet_va_gva_backend garnet_va_gva_apple_backend(void) {
    struct garnet_va_gva_backend b;
    memset(&b, 0, sizeof(b));
    b.probe = garnet_apple_probe;
    b.open_device = garnet_apple_open_device;
    b.close_device = garnet_apple_close_device;
    b.create_context = garnet_apple_create_context;
    b.destroy_context = garnet_apple_destroy_context;
    b.submit_command = garnet_apple_submit_command;
    b.query_fence = garnet_apple_query_fence;
    b.release_fence = garnet_apple_release_fence;
    b.notify_decode_failure = garnet_apple_notify_decode_failure;
    return b;
}

#endif /* __APPLE__ */
