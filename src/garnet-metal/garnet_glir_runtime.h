/*
 * Turns the OpenGL front end's shader functions (GLCoreIR / GLESIR bitcode plus the pipeline's
 * plugin data) into ordinary AIR with the system GPU compiler. Each Metal backend includes this
 * once; it uses rdna4x_prop, garnet_getenv and RDNA4LOG_WARN from the including file.
 */
#ifndef GARNET_GLIR_RUNTIME_H
#define GARNET_GLIR_RUNTIME_H

#include "garnet_glir_bridge.h"
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <unistd.h>

/* GLCoreIR / GLESIR -> LLVM AIR bridge runtime state (serialized under g_glirMu). */
typedef struct {
    BOOL tried;
    BOOL ready;
    void *llvmHandle;
    void *pluginHandle;
    garnet_glir_ops_t ops;
} GMGlirRuntimeSlot;

static pthread_mutex_t g_glirMu = PTHREAD_MUTEX_INITIALIZER;
static GMGlirRuntimeSlot g_glirSlots[2];
static char g_glirAirKey;
static char g_glirReflKey;

static uint32_t gm_fn_bitcode_type(id fn) {
    if (!fn) return GARNET_BITCODE_TYPE_AIR;
    SEL sel = sel_registerName("bitcodeType");
    if (![fn respondsToSelector:sel]) return GARNET_BITCODE_TYPE_AIR;
    Method m = class_getInstanceMethod(object_getClass(fn), sel);
    if (!m) return GARNET_BITCODE_TYPE_AIR;
    char enc[16] = { 0 };
    method_getReturnType(m, enc, sizeof(enc));
    const char *p = enc;
    while (*p == 'r' || *p == 'n' || *p == 'N' || *p == 'o' || *p == 'O' || *p == 'R' || *p == 'V') ++p;
    switch (*p) {
    case 'C': return (uint32_t)((unsigned char (*)(id, SEL))objc_msgSend)(fn, sel);
    case 'c': { signed char v = ((signed char (*)(id, SEL))objc_msgSend)(fn, sel); return v >= 0 ? (uint32_t)v : UINT32_MAX; }
    case 'B': return ((BOOL (*)(id, SEL))objc_msgSend)(fn, sel) ? 1u : 0u;
    case 'S': return (uint32_t)((unsigned short (*)(id, SEL))objc_msgSend)(fn, sel);
    case 's': { short v = ((short (*)(id, SEL))objc_msgSend)(fn, sel); return v >= 0 ? (uint32_t)v : UINT32_MAX; }
    case 'I': return ((unsigned int (*)(id, SEL))objc_msgSend)(fn, sel);
    case 'i': { int v = ((int (*)(id, SEL))objc_msgSend)(fn, sel); return v >= 0 ? (uint32_t)v : UINT32_MAX; }
    case 'Q': case 'L': {
        unsigned long long v = ((unsigned long long (*)(id, SEL))objc_msgSend)(fn, sel);
        return v <= UINT32_MAX ? (uint32_t)v : UINT32_MAX;
    }
    case 'q': case 'l': {
        long long v = ((long long (*)(id, SEL))objc_msgSend)(fn, sel);
        return (v >= 0 && v <= (long long)UINT32_MAX) ? (uint32_t)v : UINT32_MAX;
    }
    default:
        return UINT32_MAX;
    }
}

static BOOL garnet_fn_is_glir(id fn) {
    const uint32_t bt = gm_fn_bitcode_type(fn);
    return (bt == GARNET_BITCODE_TYPE_GLCOREIR || bt == GARNET_BITCODE_TYPE_GLESIR) ? YES : NO;
}

static size_t gm_glir_discover_runtime_versions(uint32_t *out, size_t cap) {
    if (!out || cap == 0u) return 0u;
    size_t n = 0u;
    char linkBuf[GARNET_GLIR_PATH_MAX];
    ssize_t lr = readlink("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/Current",
                          linkBuf, sizeof(linkBuf) - 1u);
    if (lr > 0 && (size_t)lr < sizeof(linkBuf)) {
        linkBuf[lr] = '\0';
        uint32_t ver = 0u;
        if (garnet_glir_parse_version_from_path(linkBuf, &ver)) {
            garnet_glir_push_unique_ver(ver, out, cap, &n);
        }
    }
#ifdef __APPLE__
    const uint32_t count = _dyld_image_count();
    for (uint32_t i = 0u; i < count && n < cap; ++i) {
        const char *img = _dyld_get_image_name(i);
        if (!img) continue;
        if (strstr(img, "GPUCompiler.framework/Versions/") ||
            strstr(img, "libGLDPlugin") ||
            strstr(img, "libGLVMPlugin")) {
            uint32_t ver = 0u;
            if (garnet_glir_parse_version_from_path(img, &ver)) {
                garnet_glir_push_unique_ver(ver, out, cap, &n);
            }
        }
    }
#endif
    return n;
}

static int gm_glir_device_llvm_version(id<MTLFunction> fn) {
    if (fn && [fn respondsToSelector:@selector(device)]) {
        id dev = fn.device;
        SEL sel = sel_registerName("llvmVersion");
        if (dev && [dev respondsToSelector:sel]) {
            int v = ((int (*)(id, SEL))objc_msgSend)(dev, sel);
            if (v >= (int)GARNET_GLIR_MIN_LLVM_VER && v <= (int)GARNET_GLIR_MAX_LLVM_VER) return v;
        }
    }
    return (int)GARNET_GLIR_DEFAULT_LLVM_VER;
}

static GMGlirRuntimeSlot *gm_glir_slot_ensure_locked(uint32_t bitcodeType, int deviceLlvmVer) {
    unsigned idx = (bitcodeType == GARNET_BITCODE_TYPE_GLESIR) ? 1u : 0u;
    GMGlirRuntimeSlot *slot = &g_glirSlots[idx];
    if (slot->tried) return slot->ready ? slot : NULL;
    slot->tried = YES;

    uint32_t discovered[GARNET_GLIR_MAX_PROBE_VERSIONS] = { 0u };
    const size_t ndisc = gm_glir_discover_runtime_versions(discovered, GARNET_GLIR_MAX_PROBE_VERSIONS);
    uint32_t vers[GARNET_GLIR_MAX_PROBE_VERSIONS] = { 0u };
    const size_t nvers = garnet_glir_probe_versions(
        deviceLlvmVer, discovered, ndisc, vers, GARNET_GLIR_MAX_PROBE_VERSIONS);
    for (size_t i = 0u; i < nvers; ++i) {
        char llvmPath[GARNET_GLIR_PATH_MAX];
        char plugPath[GARNET_GLIR_PATH_MAX];
        char errBuf[256] = { 0 };
        if (garnet_glir_format_paths(vers[i], bitcodeType,
                                     llvmPath, sizeof(llvmPath),
                                     plugPath, sizeof(plugPath)) != 0) {
            continue;
        }
        if (garnet_glir_load_pair(llvmPath, plugPath,
                                  &slot->llvmHandle, &slot->pluginHandle,
                                  &slot->ops, errBuf, sizeof(errBuf)) == 0) {
            slot->ops.ogl_init();
            slot->ready = YES;
            return slot;
        }
        RDNA4LOG_WARN("GLIR bridge load (%u) declined: %s", vers[i], errBuf);
    }
    return NULL;
}

static NSData *garnet_fn_bitcode_data(id<MTLFunction> fn) {
    if (!fn) return nil;
    id rawObj = rdna4x_prop(fn, "bitcodeData");
    if (![rawObj isKindOfClass:NSData.class]) return nil;
    NSData *raw = (NSData *)rawObj;
    if (!raw.length) return raw;

    /* Standard Metal AIR / LLVM bitcode / MTLB fast path. */
    if (garnet_glir_has_standard_air_magic(raw.bytes, raw.length)) return raw;

    pthread_mutex_lock(&g_glirMu);
    id cached = objc_getAssociatedObject(fn, &g_glirAirKey);
    pthread_mutex_unlock(&g_glirMu);
    if ([cached isKindOfClass:NSData.class]) return (NSData *)cached;

    const uint32_t bt = gm_fn_bitcode_type(fn);
    if (bt == GARNET_BITCODE_TYPE_AIR) return raw;

    id plugObj = rdna4x_prop(fn, "pluginData");
    NSData *plug = [plugObj isKindOfClass:NSData.class] ? (NSData *)plugObj : nil;
    const int disabled = garnet_glir_is_disabled(garnet_getenv("GARNET_NO_GLIR_BRIDGE"));
    const garnet_glir_action_t act = garnet_glir_classify(
        raw.bytes, raw.length, bt,
        plug.length ? plug.bytes : NULL, plug.length, disabled);
    if (act != GARNET_GLIR_ACTION_BRIDGE_GLCORE && act != GARNET_GLIR_ACTION_BRIDGE_GLES) {
        return raw;
    }

    const int devLlvmVer = gm_glir_device_llvm_version(fn);
    NSData *lowered = nil;
    pthread_mutex_lock(&g_glirMu);
    id again = objc_getAssociatedObject(fn, &g_glirAirKey);
    if ([again isKindOfClass:NSData.class]) {
        lowered = (NSData *)again;
    } else {
        GMGlirRuntimeSlot *slot = gm_glir_slot_ensure_locked(bt, devLlvmVer);
        if (slot) {
            uint8_t *outBytes = NULL;
            size_t outLen = 0u;
            garnet_glir_lower_rc_t lrc = garnet_glir_lower_with_ops(
                &slot->ops, raw.bytes, raw.length, plug.bytes, plug.length, &outBytes, &outLen);
            if (lrc == GARNET_GLIR_LOWER_OK && outBytes && outLen) {
                lowered = [NSData dataWithBytesNoCopy:outBytes length:outLen freeWhenDone:YES];
                objc_setAssociatedObject(fn, &g_glirAirKey, lowered, OBJC_ASSOCIATION_RETAIN);
            } else {
                RDNA4LOG_WARN("GLIR lower failed (%s)", garnet_glir_lower_rc_name(lrc));
            }
        }
    }
    pthread_mutex_unlock(&g_glirMu);
    return lowered ?: raw;
}

#endif
