/*
 * garnet_shaders.m - Production ObjC ABI shell over core/gm_shader_cache.
 * Bridges pure gm2vrt_* (ABI v2) libgarnet_m2vrt dynamic loading, GLCoreIR/GLESIR -> AIR lowering,
 * persistent 64 MiB-stack worker pool, 64-slot coalescer, WindowServer bounded
 * sync-wait recovery, render-pair & matmul2d translation, AIR reflection classes,
 * and dynamic-library/VFT Stage-2 linkage.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_shaders_internal.h"
#include "garnet_glir_bridge.h"
#include "core/gm_macho_uuid.h"
#include <dlfcn.h>
#include <limits.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <string.h>
#include <time.h>
#include <unistd.h>

__attribute__((constructor)) static void rdna4_cienv_ctor(void) {
    // Core Image's CIKL parser avoids Metal compiler reflection for string kernels.
    if (gm_cienv_apply(NULL, true) != 0)
        RDNA4LOG_ERR("could not set CI_USE_MTL_DAG_FOR_CIKL_SRC");
}

/* WindowServer bounded exclusive sync-wait state machine (tested by
 * tests/test-windowserver-shader-recovery.sh). */
static struct {
    pthread_mutex_t mu;
    bool busy;
    unsigned consec_timeouts;
    bool disabled;
} RDNA4SYNC = { .mu = PTHREAD_MUTEX_INITIALIZER };

GARNET_INTERNAL BOOL rdna4_sync_begin(BOOL isApp) {
    if (isApp) return false;
    pthread_mutex_lock(&RDNA4SYNC.mu);
    if (RDNA4SYNC.disabled || RDNA4SYNC.busy) {
        pthread_mutex_unlock(&RDNA4SYNC.mu);
        return false;
    }
    RDNA4SYNC.busy = true;
    pthread_mutex_unlock(&RDNA4SYNC.mu);
    return true;
}

GARNET_INTERNAL void rdna4_sync_end(BOOL isApp, BOOL timedOut) {
    if (isApp) return;
    pthread_mutex_lock(&RDNA4SYNC.mu);
    RDNA4SYNC.busy = false;
    if (timedOut) {
        RDNA4SYNC.consec_timeouts++;
        if (RDNA4SYNC.consec_timeouts >= 3u) RDNA4SYNC.disabled = true;
    } else {
        RDNA4SYNC.consec_timeouts = 0u;
    }
    pthread_mutex_unlock(&RDNA4SYNC.mu);
}

GARNET_INTERNAL void rdna4_sync_note_async_success(void) {
    if (!rdna4_is_ws()) return;
    pthread_mutex_lock(&RDNA4SYNC.mu);
    RDNA4SYNC.consec_timeouts = 0u;
    RDNA4SYNC.disabled = false;
    pthread_mutex_unlock(&RDNA4SYNC.mu);
}

static void rdna4x_translation_error(NSError **err, NSString *msg) {
    if (err) *err = rdna4_err(80, msg ?: @"shader translation failed");
}

static rdna4x_v4_xlib g_xlib = { 0 };
static rdna4x_v5_xlib g_v5Xlib = { 0 };
static BOOL g_xlibLoaded = NO;
static pthread_mutex_t g_xlibMu = PTHREAD_MUTEX_INITIALIZER;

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

@implementation RDNA4LinkCtx
@end

GARNET_INTERNAL BOOL rdna4x_sandboxed(void) {
    if (rdna4_is_ws()) return NO;
    const char *appContainer = getenv("APP_SANDBOX_CONTAINER_ID");
    if (appContainer && appContainer[0]) return YES;
#ifdef __APPLE__
    extern int sandbox_check(pid_t pid, const char *operation, int type, ...);
    if (sandbox_check(getpid(), NULL, 0) > 0) return YES;
#endif
    return NO;
}

#define GM_LINK_MAX_DEPS 256u

static id gm_unwrap_linked_fn(id obj) {
    if (!obj) return nil;
    SEL sel = sel_registerName("rdna4Function");
    if ([obj respondsToSelector:sel]) {
        id inner = ((id (*)(id, SEL))objc_msgSend)(obj, sel);
        if (inner) return inner;
    }
    return obj;
}

static BOOL gm_is_intersection_fn(id obj) {
    id f = gm_unwrap_linked_fn(obj);
    if (!f || ![f respondsToSelector:@selector(functionType)]) return NO;
    return ((NSUInteger (*)(id, SEL))objc_msgSend)(f, @selector(functionType)) ==
           (NSUInteger)MTLFunctionTypeIntersection;
}

static BOOL gm_collect_fn_list(NSArray *fns,
                               NSMutableArray<NSDictionary *> *dst,
                               NSMutableDictionary<NSString *, NSString *> *byName,
                               NSUInteger *totalBytes,
                               NSString **whyOut) {
    for (id raw in fns) {
        id obj = gm_unwrap_linked_fn(raw);
        if (!obj) continue;
        id nmObj = rdna4x_prop(obj, "name");
        NSString *nm = [nmObj isKindOfClass:NSString.class] ? (NSString *)nmObj : nil;
        NSData *bc = rdna4_fn_bitcode_data((id<MTLFunction>)obj);
        if (!nm.length || !bc.length) {
            if (whyOut) *whyOut = [NSString stringWithFormat:@"linked function ('%@') missing name or AIR bitcode", nm ?: @"?"];
            return NO;
        }
        NSString *sha = rdna4_fn_sha((id<MTLFunction>)obj);
        if (sha.length != 64u) sha = rdna4_sha256hex(bc);
        NSString *prev = byName[nm];
        if (prev) {
            if ([prev isEqualToString:sha]) continue;
            if (whyOut) *whyOut = [NSString stringWithFormat:@"the name '%@' is linked to two different functions", nm];
            return NO;
        }
        byName[nm] = sha;
        *totalBytes += bc.length;
        if (dst.count >= GM_LINK_MAX_DEPS || *totalBytes > GM_XLATE_MAX_AIR || bc.length > GM_XLATE_MAX_AIR) {
            if (whyOut) *whyOut = @"too many linked functions or too much bitcode";
            return NO;
        }
        [dst addObject:@{
            @"name": nm,
            @"symbol": nm,
            @"sha": sha,
            @"bytes": bc,
            @"bc": bc,
        }];
    }
    return YES;
}

static int gm_rt_ift_link_sha(
    char out[65],
    const char *entry_sha,
    size_t ndeps, const char *const *dep_names, const char *const *dep_shas,
    size_t ndynlibs, const char *const *dynlib_names, const char *const *dynlib_shas,
    size_t nvis, const char *const *vis_names, const char *const *vis_shas,
    size_t nift, const char *const *ift_names, const char *const *ift_shas)
{
    if (!out) return -1;
    out[0] = '\0';
    if (!rdna4dl_hex_sha_ok(entry_sha)) return -1;
    if (ndeps > 4096u || ndynlibs > 4096u || nvis > 4096u || nift > 4096u) return -1;
    if ((ndeps && (!dep_names || !dep_shas)) ||
        (ndynlibs && (!dynlib_names || !dynlib_shas)) ||
        (nvis && (!vis_names || !vis_shas)) ||
        (nift && (!ift_names || !ift_shas)))
        return -1;

    size_t total = ndeps + ndynlibs + nvis + nift;
    rdna4dl_key_item_t *items = (rdna4dl_key_item_t *)calloc(total ? total : 1u, sizeof(*items));
    if (!items) return -1;

    size_t pos = 0u;
    for (size_t i = 0u; i < ndeps; ++i) {
        if (!dep_names[i] || !dep_names[i][0] || !rdna4dl_hex_sha_ok(dep_shas[i])) { free(items); return -1; }
        items[pos++] = (rdna4dl_key_item_t){ 1u, dep_names[i], dep_shas[i] };
    }
    for (size_t i = 0u; i < ndynlibs; ++i) {
        if (!dynlib_names[i] || !dynlib_names[i][0] || !rdna4dl_hex_sha_ok(dynlib_shas[i])) { free(items); return -1; }
        items[pos++] = (rdna4dl_key_item_t){ 2u, dynlib_names[i], dynlib_shas[i] };
    }
    for (size_t i = 0u; i < nvis; ++i) {
        if (!vis_names[i] || !vis_names[i][0] || !rdna4dl_hex_sha_ok(vis_shas[i])) { free(items); return -1; }
        items[pos++] = (rdna4dl_key_item_t){ 3u, vis_names[i], vis_shas[i] };
    }
    for (size_t i = 0u; i < nift; ++i) {
        if (!ift_names[i] || !ift_names[i][0] || !rdna4dl_hex_sha_ok(ift_shas[i])) { free(items); return -1; }
        items[pos++] = (rdna4dl_key_item_t){ 4u, ift_names[i], ift_shas[i] };
    }
    if (total > 1u) qsort(items, total, sizeof(*items), rdna4dl_key_item_cmp);

    rdna4dl_sha256_ctx ctx;
    rdna4dl_sha256_init(&ctx);
    static const char tag[] = "rdna4x-stage3-v1\n";
    rdna4dl_sha256_update(&ctx, tag, sizeof(tag) - 1u);
    rdna4dl_sha256_update(&ctx, entry_sha, 64u);
    rdna4dl_sha256_update(&ctx, "\n", 1u);
    for (size_t i = 0u; i < total; ++i) {
        if (i > 0u && rdna4dl_key_item_cmp(&items[i], &items[i - 1u]) == 0) continue;
        uint8_t sec = items[i].section;
        rdna4dl_sha256_update(&ctx, &sec, 1u);
        rdna4dl_sha256_update(&ctx, items[i].name, strlen(items[i].name));
        rdna4dl_sha256_update(&ctx, "\0", 1u);
        rdna4dl_sha256_update(&ctx, items[i].sha, 64u);
        rdna4dl_sha256_update(&ctx, "\n", 1u);
    }
    free(items);

    uint8_t dig[32];
    rdna4dl_sha256_final(&ctx, dig);
    gm_hex_encode(dig, 32u, out);
    return 0;
}

static BOOL gm_rt_link_collect(id linkedFns, id preloadedLibs,
                               NSArray<NSDictionary *> **depsOut,
                               NSArray<NSDictionary *> **visOut,
                               NSArray<NSDictionary *> **iftOut,
                               NSArray<NSDictionary *> **libsOut,
                               NSString **whyOut) {
    if (whyOut) *whyOut = nil;
    NSMutableArray<id> *pubFns = [NSMutableArray array];
    NSMutableArray<id> *privFns = [NSMutableArray array];
    NSMutableArray<id> *binFns = [NSMutableArray array];
    NSMutableArray<id> *iftRaw = [NSMutableArray array];

    if (linkedFns) {
        id visArr = rdna4x_prop(linkedFns, "functions");
        if ([visArr isKindOfClass:NSArray.class]) {
            for (id fnObj in (NSArray *)visArr) {
                if (gm_is_intersection_fn(fnObj)) [iftRaw addObject:fnObj];
                else [pubFns addObject:fnObj];
            }
        }
        id binArr = rdna4x_prop(linkedFns, "binaryFunctions");
        if ([binArr isKindOfClass:NSArray.class]) {
            for (id fnObj in (NSArray *)binArr) {
                if (gm_is_intersection_fn(fnObj)) [iftRaw addObject:fnObj];
                else { [pubFns addObject:fnObj]; [binFns addObject:fnObj]; }
            }
        }
        id privArr = rdna4x_prop(linkedFns, "privateFunctions");
        if ([privArr isKindOfClass:NSArray.class]) {
            for (id fnObj in (NSArray *)privArr) {
                if (gm_is_intersection_fn(fnObj)) [iftRaw addObject:fnObj];
                else [privFns addObject:fnObj];
            }
        }
        id gr = rdna4x_prop(linkedFns, "groups");
        if ([gr isKindOfClass:NSDictionary.class]) {
            for (id k in [(NSDictionary *)gr allKeys]) {
                id v = ((NSDictionary *)gr)[k];
                if ([v isKindOfClass:NSArray.class]) {
                    for (id fnObj in (NSArray *)v) {
                        if (gm_is_intersection_fn(fnObj)) [iftRaw addObject:fnObj];
                        else [pubFns addObject:fnObj];
                    }
                }
            }
        }
    }
    if (!iftOut && iftRaw.count > 0u) {
        if (whyOut) *whyOut = @"intersection functions are not permitted on this pipeline stage";
        return NO;
    }

    NSMutableArray<NSDictionary *> *visArr = [NSMutableArray array];
    NSMutableDictionary<NSString *, NSString *> *visByName = [NSMutableDictionary dictionary];
    NSUInteger visBytes = 0u;
    if (!gm_collect_fn_list(pubFns, visArr, visByName, &visBytes, whyOut)) return NO;

    NSMutableArray<NSDictionary *> *depArr = [visArr mutableCopy];
    NSMutableDictionary<NSString *, NSString *> *depByName = [visByName mutableCopy];
    NSUInteger depBytes = visBytes;
    if (!gm_collect_fn_list(privFns, depArr, depByName, &depBytes, whyOut)) return NO;

    NSMutableArray<NSDictionary *> *iftArr = [NSMutableArray array];
    NSMutableDictionary<NSString *, NSString *> *iftByName = [NSMutableDictionary dictionary];
    NSUInteger iftBytes = 0u;
    if (!gm_collect_fn_list(iftRaw, iftArr, iftByName, &iftBytes, whyOut)) return NO;

    NSMutableArray<NSDictionary *> *libArr = [NSMutableArray array];
    NSMutableSet<NSString *> *seenMods = [NSMutableSet set];
    NSUInteger libBytes = 0u;
    if ([preloadedLibs isKindOfClass:NSArray.class]) {
        for (id dl in (NSArray *)preloadedLibs) {
            if (![dl respondsToSelector:@selector(rdna4PayloadModules)] ||
                ![dl respondsToSelector:@selector(installName)]) {
                if (whyOut) *whyOut = @"preloadedLibraries contains an unsupported dynamic library object";
                return NO;
            }
            NSArray<NSDictionary *> *mods = [(id<RDNA4DynamicLibraryInternal>)dl rdna4PayloadModules];
            if (!mods.count) {
                if (whyOut) *whyOut = @"preloaded dynamic library has no AIR/LLVM payload modules";
                return NO;
            }
            for (NSDictionary *m in mods) {
                NSData *d = [m[@"data"] isKindOfClass:NSData.class] ? m[@"data"] :
                            ([m[@"bytes"] isKindOfClass:NSData.class] ? m[@"bytes"] : nil);
                if (!d.length) continue;
                NSString *mn = [m[@"name"] isKindOfClass:NSString.class] ? m[@"name"] :
                               ([m[@"symbol"] isKindOfClass:NSString.class] ? m[@"symbol"] : @"dylib");
                NSString *ms = [m[@"sha"] isKindOfClass:NSString.class] ? m[@"sha"] : rdna4_sha256hex(d);
                NSString *dedup = [NSString stringWithFormat:@"%@|%@", mn, ms];
                if ([seenMods containsObject:dedup]) continue;
                [seenMods addObject:dedup];
                if (libArr.count >= GM_LINK_MAX_DEPS || d.length > RDNA4DL_MAX_FILE_BYTES - libBytes) {
                    if (whyOut) *whyOut = @"too many preloaded dynamic library modules or total size exceeds limit";
                    return NO;
                }
                libBytes += d.length;
                [libArr addObject:@{
                    @"name": mn,
                    @"symbol": mn,
                    @"kind": m[@"kind"] ?: @(RDNA4DL_PAYLOAD_AIR_BITCODE),
                    @"data": d,
                    @"bytes": d,
                    @"sha": ms,
                }];
            }
        }
    }
    for (id rawBf in binFns) {
        id bf = gm_unwrap_linked_fn(rawBf);
        id nmObj = rdna4x_prop(bf, "name");
        NSString *nm = [nmObj isKindOfClass:NSString.class] ? (NSString *)nmObj : nil;
        NSData *bc = rdna4_fn_bitcode_data((id<MTLFunction>)bf);
        if (!nm.length || !bc.length) continue;
        NSString *sha = rdna4_fn_sha((id<MTLFunction>)bf);
        if (sha.length != 64u) sha = rdna4_sha256hex(bc);
        NSString *dedup = [NSString stringWithFormat:@"binfn:%@|%@", nm, sha];
        if ([seenMods containsObject:dedup]) continue;
        [seenMods addObject:dedup];
        if (libArr.count >= GM_LINK_MAX_DEPS || bc.length > RDNA4DL_MAX_FILE_BYTES - libBytes) {
            if (whyOut) *whyOut = @"too many preloaded dynamic library / binaryFunction modules or total size exceeds limit";
            return NO;
        }
        libBytes += bc.length;
        NSString *bmodName = [NSString stringWithFormat:@"binfn:%@", nm];
        [libArr addObject:@{
            @"name": bmodName,
            @"symbol": bmodName,
            @"kind": @(RDNA4DL_PAYLOAD_AIR_BITCODE),
            @"data": bc,
            @"bytes": bc,
            @"sha": sha,
        }];
    }

    if (depsOut) *depsOut = depArr;
    if (visOut) *visOut = visArr;
    if (iftOut) *iftOut = iftArr;
    if (libsOut) *libsOut = libArr;
    return YES;
}

GARNET_INTERNAL BOOL rdna4x_stage2_link_collect(id linkedFns, id preloadedLibs,
                                                NSArray<NSDictionary *> **depsOut,
                                                NSArray<NSDictionary *> **visOut,
                                                NSArray<NSDictionary *> **libsOut,
                                                NSString **whyOut) {
    return gm_rt_link_collect(linkedFns, preloadedLibs, depsOut, visOut, NULL, libsOut, whyOut);
}

GARNET_INTERNAL NSString *rdna4x_xlib_path(void) {
    const char *envM2vrt = garnet_getenv("GARNET_M2VRT_LIB");
    if (envM2vrt && envM2vrt[0]) return [NSString stringWithUTF8String:envM2vrt];
    const char *envPath = garnet_getenv("GARNET_XLATE_LIB");
    if (envPath && envPath[0]) return [NSString stringWithUTF8String:envPath];
    NSBundle *b = [NSBundle bundleForClass:GarnetDevice.class];
    NSString *rp = b.resourcePath ? [b.resourcePath stringByAppendingPathComponent:@GM2VRT_LIB_NAME] : nil;
    if (rp.length && access(rp.fileSystemRepresentation, R_OK) == 0) return rp;
    NSString *fp = b.privateFrameworksPath ? [b.privateFrameworksPath stringByAppendingPathComponent:@GM2VRT_LIB_NAME] : nil;
    if (fp.length && access(fp.fileSystemRepresentation, R_OK) == 0) return fp;
    return rp ?: (fp ?: @GM2VRT_LIB_NAME);
}

GARNET_INTERNAL const rdna4x_v4_xlib *rdna4x_v4_ensure_xlib(NSError **err) {
    char loadErr[256] = { 0 };
    pthread_mutex_lock(&g_xlibMu);
    if (!g_xlibLoaded) {
        NSString *p = rdna4x_xlib_path();
        if (rdna4x_v4_xlib_load(&g_xlib, p.UTF8String, loadErr, sizeof(loadErr)) == 0) {
            (void)rdna4x_v5_xlib_load(&g_v5Xlib, &g_xlib);
            g_xlibLoaded = YES;
        } else {
            if (g_xlib.dl) dlclose(g_xlib.dl);
            memset(&g_xlib, 0, sizeof(g_xlib));
            memset(&g_v5Xlib, 0, sizeof(g_v5Xlib));
        }
    }
    BOOL ok = g_xlibLoaded && g_xlib.dl != NULL &&
              g_xlib.translate_stage != NULL && g_xlib.freep != NULL;
    pthread_mutex_unlock(&g_xlibMu);
    if (!ok) {
        rdna4x_translation_error(err, loadErr[0]
            ? [NSString stringWithUTF8String:loadErr]
            : @"libgarnet_m2vrt.dylib unavailable");
        return NULL;
    }
    return &g_xlib;
}

GARNET_INTERNAL const rdna4x_v5_xlib *rdna4x_v5_ensure_xlib(void) {
    if (!rdna4x_v4_ensure_xlib(NULL)) return NULL;
    pthread_mutex_lock(&g_xlibMu);
    const BOOL avail = g_v5Xlib.available != 0;
    pthread_mutex_unlock(&g_xlibMu);
    return avail ? &g_v5Xlib : NULL;
}

GARNET_INTERNAL BOOL rdna4x_active(void) {
    return rdna4x_v4_ensure_xlib(NULL) != NULL;
}

GARNET_INTERNAL rdna4x_v4_device_profile_t rdna4_v4_device_profile(void) {
    rdna4x_v4_device_profile_t prof;
    memset(&prof, 0, sizeof(prof));
    prof.struct_size = (uint32_t)sizeof(prof);
    prof.version = RDNA4X_V4_ABI_VERSION;
    if (!RDNA4R.ok) return prof;

    uint64_t f = 0ull;
    if (RDNA4R.bufferAddress) f |= RDNA4X_V4_FEAT_BUFFER_DEVICE_ADDRESS;
    if (RDNA4R.shaderInt64) f |= RDNA4X_V4_FEAT_SHADER_INT64;
    if (RDNA4R.shaderFloat16) f |= RDNA4X_V4_FEAT_SHADER_FLOAT16;
    if (RDNA4R.shaderInt16) f |= RDNA4X_V4_FEAT_SHADER_INT16;
    if (RDNA4R.shaderInt8) f |= RDNA4X_V4_FEAT_SHADER_INT8;
    if (RDNA4R.nullDescriptors) f |= RDNA4X_V4_FEAT_NULL_DESCRIPTOR;
    if (RDNA4R.scalarBlockLayout) f |= RDNA4X_V4_FEAT_SCALAR_BLOCK_LAYOUT;
    if (RDNA4R.subgroupSizeControl) f |= RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL;
    if (RDNA4R.computeFullSubgroups) f |= RDNA4X_V4_FEAT_COMPUTE_FULL_SUBGROUPS;
    if (RDNA4R.zeroInitWorkgroupMemory) f |= RDNA4X_V4_FEAT_ZERO_INIT_WORKGROUP_MEM;
    if (RDNA4R.pipelineRobustness) f |= RDNA4X_V4_FEAT_PIPELINE_ROBUSTNESS;
    if (RDNA4R.robustTexelBuffers) f |= RDNA4X_V4_FEAT_ROBUST_BUFFER_ACCESS2;
    if (RDNA4R.robustBufferAccessUAB) f |= RDNA4X_V4_FEAT_ROBUST_BUFFER_UAB;
    if (RDNA4R.robustImageAccess2) f |= RDNA4X_V4_FEAT_ROBUST_IMAGE_ACCESS2;
    if (RDNA4R.rayQuery) f |= RDNA4X_V4_FEAT_RAY_QUERY;
    if (RDNA4R.accelStruct) {
        f |= RDNA4X_V4_FEAT_ACCEL_STRUCT;
        if (RDNA4R.multiLevelRayTracing) f |= RDNA4X_V4_FEAT_MULTI_LEVEL_RT;
    }
    if (RDNA4R.meshShader) f |= RDNA4X_V4_FEAT_MESH_SHADER;
    if (RDNA4R.tessellation) f |= RDNA4X_V4_FEAT_TESSELLATION;
    if (RDNA4R.storageImageReadWithoutFormat) f |= RDNA4X_V4_FEAT_STORAGE_IMAGE_READ_WO;
    if (RDNA4R.storageImageWriteWithoutFormat) f |= RDNA4X_V4_FEAT_STORAGE_IMAGE_WRITE_WO;
    if (RDNA4R.fragmentStoresAndAtomics) f |= RDNA4X_V4_FEAT_FRAGMENT_STORES_ATOMICS;
    if (RDNA4R.vertexStoresAndAtomics) f |= RDNA4X_V4_FEAT_VERTEX_STORES_ATOMICS;
    if (RDNA4R.descriptorIndexing) f |= RDNA4X_V4_FEAT_DESCRIPTOR_INDEXING;
    if (RDNA4R.maintenance4) f |= RDNA4X_V4_FEAT_MAINTENANCE4;
    if (RDNA4R.synchronization2) f |= RDNA4X_V4_FEAT_SYNCHRONIZATION2;
    if (RDNA4R.vulkanMemoryModel) f |= RDNA4X_V4_FEAT_VULKAN_MEMORY_MODEL;
    if (RDNA4R.storageBuffer16BitAccess) f |= RDNA4X_V4_FEAT_STORAGE_16BIT;
    if (RDNA4R.storageBuffer8BitAccess) f |= RDNA4X_V4_FEAT_STORAGE_8BIT;
    if (RDNA4R.atomicInt64) f |= RDNA4X_V4_FEAT_INT64_ATOMICS;
    if (RDNA4R.coreDev.feats.cooperative_matrix) f |= RDNA4X_V4_FEAT_COOPERATIVE_MATRIX;
    if (RDNA4R.coreDev.feats.shader_bfloat16) f |= RDNA4X_V4_FEAT_SHADER_BFLOAT16;
    if (RDNA4R.coreDev.feats.shader_float8) f |= RDNA4X_V4_FEAT_SHADER_FLOAT8;
    if (RDNA4R.barycentric || RDNA4R.coreDev.feats.fragment_shader_barycentric) f |= RDNA4X_V4_FEAT_FRAGMENT_SHADER_BARYCENTRIC;
    if (RDNA4R.shaderResourceResidency) f |= RDNA4X_V4_FEAT_SHADER_RESOURCE_RESIDENCY;
    if (RDNA4R.coreDev.vk.get_pd_features2 && RDNA4R.pd != VK_NULL_HANDLE) {
        VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
        RDNA4R.coreDev.vk.get_pd_features2(RDNA4R.pd, &f2);
        if (f2.features.shaderResourceMinLod) f |= RDNA4X_V4_FEAT_SHADER_RESOURCE_MIN_LOD;
    }
    if (RDNA4R.fragInterlock) f |= RDNA4X_V4_FEAT_FRAGMENT_SHADER_PIXEL_INTERLOCK;
    if (RDNA4R.shaderSplitBarrier) f |= RDNA4X_V4_FEAT_SHADER_SPLIT_BARRIER;
    if (RDNA4R.coreDev.feats.garnet_swmmac) f |= RDNA4X_V4_FEAT_GARNET_SWMMAC;
    if (RDNA4R.shaderIntegerDotProduct) f |= RDNA4X_V4_FEAT_INT_DOT_PRODUCT;
    const char *hwExtsEnv = garnet_getenv("GARNET_M2V_HW_EXTS");
    const BOOL hwExts = (!hwExtsEnv || strcmp(hwExtsEnv, "0") != 0) ? YES : NO;
    if (hwExts) {
        const gm_vk_features_t *vf = &RDNA4R.coreDev.feats;
        if (vf->atomic_float_buffer && vf->atomic_float_buffer_add &&
            vf->atomic_float_shared && vf->atomic_float_shared_add &&
            vf->atomic_float_image && vf->atomic_float_image_add) {
            f |= RDNA4X_V4_FEAT_ATOMIC_FLOAT32;
        }
        if (vf->atomic_float_buffer_minmax && vf->atomic_float_shared_minmax &&
            vf->atomic_float_image_minmax) {
            f |= RDNA4X_V4_FEAT_ATOMIC_FLOAT32_MINMAX;
        }
        if (vf->compute_derivatives_linear && vf->compute_derivatives_quads) {
            f |= RDNA4X_V4_FEAT_COMPUTE_DERIVATIVES;
        }
        if (vf->maintenance8) f |= RDNA4X_V4_FEAT_MAINTENANCE8;
        if (vf->shader_maximal_reconvergence) f |= RDNA4X_V4_FEAT_MAXIMAL_RECONVERGENCE;
        if (vf->shader_subgroup_uniform_control_flow) f |= RDNA4X_V4_FEAT_SUBGROUP_UNIFORM_CF;
        if (vf->shader_fma_float32 && vf->shader_fma_float16) f |= RDNA4X_V4_FEAT_SHADER_FMA;
        if (vf->shader_subgroup_rotate && vf->shader_subgroup_rotate_clustered) {
            f |= RDNA4X_V4_FEAT_SUBGROUP_ROTATE;
        }
        if (vf->workgroup_memory_explicit_layout) f |= RDNA4X_V4_FEAT_WORKGROUP_EXPLICIT_LAYOUT;
        if (vf->shader_quad_control && vf->shader_maximal_reconvergence) {
            f |= RDNA4X_V4_FEAT_SHADER_QUAD_CONTROL;
        }
        if (vf->ordered_color_access) f |= RDNA4X_V4_FEAT_ROAA_COLOR;
        if (vf->attachment_feedback_loop_layout) f |= RDNA4X_V4_FEAT_ATTACHMENT_FEEDBACK_LOOP;
        if (vf->shader_stencil_export) f |= RDNA4X_V4_FEAT_SHADER_STENCIL_EXPORT;
        if (vf->provoking_vertex_last) f |= RDNA4X_V4_FEAT_PROVOKING_VERTEX_LAST;
        if (vf->border_color_swizzle && vf->border_color_swizzle_from_image) {
            f |= RDNA4X_V4_FEAT_BORDER_COLOR_SWIZZLE;
        }
        if (vf->depth_clamp_control && vf->depth_clip_enable) {
            f |= RDNA4X_V4_FEAT_DEPTH_CLAMP_CLIP;
        }
        if (vf->shader_float64) f |= RDNA4X_V4_FEAT_SHADER_FLOAT64;
        if (vf->storage_io16 && vf->storage_push_constant16 && vf->storage_push_constant8) {
            f |= RDNA4X_V4_FEAT_STORAGE_IO16_PC;
        }
        if (vf->atomic_float16 && RDNA4R.shaderFloat16) {
            f |= RDNA4X_V4_FEAT_ATOMIC_FLOAT16;
        }
        if (vf->image_int64_atomics && RDNA4R.shaderInt64) {
            f |= RDNA4X_V4_FEAT_IMAGE_INT64_ATOMICS;
        }
    }

    prof.api_version = RDNA4R.vkApiVersion ? RDNA4R.vkApiVersion : VK_API_VERSION_1_3;
    prof.max_push_constants_size = RDNA4R.lim.maxPushConstantsSize ? RDNA4R.lim.maxPushConstantsSize : 256u;
    prof.subgroup_size = RDNA4R.subgroupSize ? RDNA4R.subgroupSize : 32u;
    prof.min_subgroup_size = RDNA4R.minSubgroupSize ? RDNA4R.minSubgroupSize : 32u;
    prof.max_subgroup_size = RDNA4R.maxSubgroupSize ? RDNA4R.maxSubgroupSize : 64u;
    prof.max_compute_shared_memory_size = RDNA4R.lim.maxComputeSharedMemorySize ? RDNA4R.lim.maxComputeSharedMemorySize : 65536u;
    prof.max_compute_workgroup_invocations = RDNA4R.lim.maxComputeWorkGroupInvocations ? RDNA4R.lim.maxComputeWorkGroupInvocations : 1024u;
    prof.max_compute_workgroup_size_x = RDNA4R.lim.maxComputeWorkGroupSize[0] ? RDNA4R.lim.maxComputeWorkGroupSize[0] : 1024u;
    prof.max_compute_workgroup_size_y = RDNA4R.lim.maxComputeWorkGroupSize[1] ? RDNA4R.lim.maxComputeWorkGroupSize[1] : 1024u;
    prof.max_compute_workgroup_size_z = RDNA4R.lim.maxComputeWorkGroupSize[2] ? RDNA4R.lim.maxComputeWorkGroupSize[2] : 64u;
    prof.min_storage_buffer_offset_alignment = (uint32_t)(RDNA4R.lim.minStorageBufferOffsetAlignment ? RDNA4R.lim.minStorageBufferOffsetAlignment : 16u);
    prof.max_storage_buffer_range = RDNA4R.lim.maxStorageBufferRange ? RDNA4R.lim.maxStorageBufferRange : UINT32_MAX;
    prof.feature_flags = f;
    return prof;
}

GARNET_INTERNAL uint64_t rdna4_v4_rt_option_flags(id<MTLFunction> fn) {
    (void)fn;
    uint64_t opts = 0ull;
    if (RDNA4R.rayQuery && RDNA4R.bufferAddress) {
        if (rdna4_rt_curves_enabled()) opts |= RDNA4X_V4_OPT_RT_CURVES;
        if (rdna4_rt_motion_enabled()) opts |= RDNA4X_V4_OPT_RT_MOTION;
        opts |= RDNA4X_V4_OPT_RT_IFT;
    }
    return opts;
}

GARNET_INTERNAL BOOL rdna4x_v4_profile_fingerprint(uint8_t out32[32]) {
    if (!out32) return NO;
    rdna4x_v4_device_profile_t prof = rdna4_v4_device_profile();
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(NULL);
    if (xl && xl->profile_fingerprint) {
        char ebuf[128] = { 0 };
        if (xl->profile_fingerprint(&prof, out32, ebuf, sizeof(ebuf)) == 0) {
            return YES;
        }
    }
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "%s-v%u-w%u-%016llx",
                     GM_XLATE_V4_KEY_TAG, RDNA4X_V4_ABI_VERSION, RDNA4X_V4_WMMA_VERSION,
                     (unsigned long long)prof.feature_flags);
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, buf, n > 0 ? (size_t)n : 0u);
    gm_sha256_final(&ctx, out32);
    return YES;
}

GARNET_INTERNAL rdna4x_v5_device_profile_t rdna4x_v5_device_profile(void) {
    rdna4x_v4_device_profile_t p4 = rdna4_v4_device_profile();
    rdna4x_v5_device_profile_t p5;
    rdna4x_v5_profile_from_v4(&p5, &p4, 0ull);
    return p5;
}

GARNET_INTERNAL BOOL rdna4x_v5_profile_fingerprint(uint8_t out32[32]) {
    if (!out32) return NO;
    const rdna4x_v5_xlib *xl5 = rdna4x_v5_ensure_xlib();
    if (xl5 && xl5->profile_fingerprint) {
        rdna4x_v5_device_profile_t p5 = rdna4x_v5_device_profile();
        char ebuf[128] = { 0 };
        if (xl5->profile_fingerprint(&p5, out32, ebuf, sizeof(ebuf)) == 0) {
            return YES;
        }
    }
    return rdna4x_v4_profile_fingerprint(out32);
}

GARNET_INTERNAL NSString *rdna4x_v4_user_dir(void) {
    if (RDNA4R.cachePlan.xlate_dir[0] == '/') {
        return [NSString stringWithUTF8String:RDNA4R.cachePlan.xlate_dir];
    }
    if (RDNA4R.cachePlan.use_memcache_only ||
        strcmp(RDNA4R.cachePlan.xlate_dir, GM_XLATE_MEMCACHE_DIR) == 0) {
        return @GM_XLATE_MEMCACHE_DIR;
    }
    char outDir[GM_XLATE_PATH_MAX] = { 0 };
    uint8_t fpBytes[32];
    char fpSha[65];
    uint8_t xlUuid[16];
    char xlUuidHex[33] = { 0 };
    if (rdna4x_file_uuid(rdna4x_xlib_path().fileSystemRepresentation, xlUuid))
        gm_hex_encode(xlUuid, sizeof(xlUuid), xlUuidHex);
    (void)rdna4x_v4_profile_fingerprint(fpBytes);
    gm_xlate_dir_key(fpSha, xlUuidHex, RDNA4R.osVersion, fpBytes);
    const char *tmpEnv = getenv("TMPDIR");
    char tmpReal[PATH_MAX];
    const char *tmpBase = (tmpEnv && tmpEnv[0]) ? tmpEnv : "/private/tmp";
    if (tmpBase[0] == '/' && realpath(tmpBase, tmpReal) != NULL) tmpBase = tmpReal;
    gm_xlate_select_disk_cache(tmpBase, "/private/tmp",
                               GM_XLATE_V4_CACHE_SUB, fpSha, outDir, sizeof(outDir));
    return outDir[0] ? [NSString stringWithUTF8String:outDir] : @GM_XLATE_MEMCACHE_DIR;
}

GARNET_INTERNAL int rdna4x_run_on_worker_stack(void *(*fn)(void *), void *arg) {
    if (!fn) return -1;
    if (RDNA4R.xlateCtx.pool_ready) {
        (void)garnet_xlate_pool_run(&RDNA4R.xlateCtx.pool, fn, arg);
        return 0;
    }
    (void)fn(arg);
    return 0;
}

GARNET_INTERNAL id rdna4x_prop(id obj, const char *selName) {
    if (!obj || !selName) return nil;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(obj, s);
}

GARNET_INTERNAL BOOL rdna4x_bool_prop(id obj, const char *selName) {
    if (!obj || !selName) return NO;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return NO;
    return ((BOOL (*)(id, SEL))objc_msgSend)(obj, s);
}

GARNET_INTERNAL BOOL rdna4x_array_nonempty(id obj, const char *key) {
    if (!obj) return NO;
    id arr = key ? rdna4x_prop(obj, key) : obj;
    return [arr isKindOfClass:NSArray.class] && [(NSArray *)arr count] > 0;
}

GARNET_INTERNAL BOOL rdna4x_file_path(char *out, size_t cap, const char *dir,
                                      const char *sha, const char *ext) {
    if (!out || cap < 8u || !dir || !dir[0] || !sha || !sha[0] || !ext) return NO;
    int n = snprintf(out, cap, "%s/%s%s", dir, sha, ext);
    return (n > 0 && (size_t)n < cap) ? YES : NO;
}

GARNET_INTERNAL BOOL rdna4x_file_uuid(const char *path, uint8_t uuidOut[16]) {
    if (!uuidOut) return NO;
    memset(uuidOut, 0, 16u);
    if (!path || !path[0]) return NO;
    return gm_macho_read_uuid_file(path, uuidOut) == 0 ? YES : NO;
}

/* ---- GLCoreIR / GLESIR Bitcode Lowering (OpenGL-on-Metal) ---- */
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

GARNET_INTERNAL BOOL rdna4_fn_is_glir(id fn) {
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

GARNET_INTERNAL NSData *rdna4_fn_bitcode_data(id<MTLFunction> fn) {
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

static BOOL gm_v4_air_may_have_matmul2d(NSData *air, NSString *name) {
    if (name.length) {
        const char *nm = name.UTF8String;
        if (nm && (strstr(nm, "matmul2d") || strstr(nm, "mpp") || strstr(nm, "tensor_ops"))) {
            return YES;
        }
    }
    if (!air || air.length < 3u) return NO;
    const void *bytes = air.bytes;
    const size_t len = air.length;
    return (memmem(bytes, len, "matmul2d", 8u) != NULL ||
            memmem(bytes, len, "tensor_ops", 10u) != NULL ||
            memmem(bytes, len, "mpp", 3u) != NULL) ? YES : NO;
}

static char gm_fn_sha_assoc_key;

typedef struct {
    BOOL wideBuffers;
    BOOL noFoldMatmul2d;
    uint32_t fastpathOpts;
} gm_v4_env_flags_t;

static gm_v4_env_flags_t gm_v4_cached_env_flags(void) {
    static dispatch_once_t once;
    static gm_v4_env_flags_t cached;
    dispatch_once(&once, ^{
        const char *wideEnv = garnet_getenv("GARNET_XLATE_V4_WIDE_BUFFERS");
        cached.wideBuffers = (wideEnv && strcmp(wideEnv, "1") == 0) ? YES : NO;
        const char *noFold = garnet_getenv("GARNET_NO_FOLD_MATMUL2D");
        cached.noFoldMatmul2d = (noFold && strcmp(noFold, "1") == 0) ? YES : NO;
        cached.fastpathOpts = rdna4x_v4_apply_fastpath_env(0u, garnet_getenv("GARNET_NATIVE_FASTPATH"));
    });
    return cached;
}

static uint32_t gm_v4_stage_opt_flags(id<MTLFunction> fn, RDNA4LinkCtx *lctx,
                                      NSData *air, BOOL *wantMatmulOut) {
    const gm_v4_env_flags_t env = gm_v4_cached_env_flags();
    uint32_t opts = (uint32_t)rdna4_v4_rt_option_flags(fn) | env.fastpathOpts;
    if (env.wideBuffers) opts |= RDNA4X_V4_OPT_WIDE_BUFFERS;
    if (lctx && lctx->openCLMode) opts |= RDNA4X_V4_OPT_OPENCL_MODE;
    const BOOL isKernel = (fn && [fn respondsToSelector:@selector(functionType)] &&
                           fn.functionType == MTLFunctionTypeKernel) ? YES : NO;
    if (isKernel && env.noFoldMatmul2d) opts |= RDNA4X_V4_OPT_NO_FOLD_MATMUL2D;
    if (wantMatmulOut) {
        NSString *fnName = (fn && [fn respondsToSelector:@selector(name)]) ? fn.name : nil;
        *wantMatmulOut = (isKernel &&
                          !(opts & RDNA4X_V4_OPT_OPENCL_MODE) &&
                          (!lctx || (!lctx->hasStageInput && !lctx->deps.count && !lctx->dynlibs.count && !lctx->intersectionFns.count)) &&
                          !env.noFoldMatmul2d &&
                          RDNA4R.coreDev.feats.cooperative_matrix &&
                          gm_v4_air_may_have_matmul2d(air, fnName))
                         ? YES : NO;
    }
    return opts;
}

GARNET_INTERNAL NSString *rdna4_fn_sha_with_opts(id<MTLFunction> fn, uint32_t extraOptFlags) {
    if (!fn) return @"";
    if (extraOptFlags == 0u) {
        id cached = objc_getAssociatedObject(fn, &gm_fn_sha_assoc_key);
        if (cached && [cached isKindOfClass:[NSString class]]) {
            return (NSString *)cached;
        }
    }
    NSData *bc = rdna4_fn_bitcode_data(fn);
    if (!bc.length) return @"";
    NSString *nm = ([fn respondsToSelector:@selector(name)] ? fn.name : nil) ?: @"";
    const char *nmUtf8 = nm.UTF8String ?: "";
    const uint32_t optFlags = gm_v4_stage_opt_flags(fn, nil, nil, NULL) | extraOptFlags;
    const BOOL isKernel = ([fn respondsToSelector:@selector(functionType)] &&
                           fn.functionType == MTLFunctionTypeKernel) ? YES : NO;
    const uint32_t extraFlags = (isKernel ? 1u : 0u) |
                                (RDNA4R.coreDev.feats.cooperative_matrix ? 2u : 0u);
    char hex[65];
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, bc.bytes, bc.length);
    gm_sha256_update(&ctx, nmUtf8, strlen(nmUtf8));
    gm_sha256_update(&ctx, &optFlags, sizeof(optFlags));
    gm_sha256_update(&ctx, &extraFlags, sizeof(extraFlags));
    uint8_t dig[32];
    gm_sha256_final(&ctx, dig);
    gm_hex_encode(dig, 32u, hex);
    NSString *out = [NSString stringWithUTF8String:hex];
    if (extraOptFlags == 0u && out.length == 64u) {
        objc_setAssociatedObject(fn, &gm_fn_sha_assoc_key, out, OBJC_ASSOCIATION_COPY_NONATOMIC);
    }
    return out;
}

GARNET_INTERNAL NSString *rdna4_fn_sha(id<MTLFunction> fn) {
    return rdna4_fn_sha_with_opts(fn, 0u);
}

__attribute__((unused)) GARNET_INTERNAL NSString *rdna4x_cached_refusal(NSString *sha) {
    (void)sha;
    return nil;
}

typedef struct {
    const rdna4x_v4_xlib *xl;
    const uint8_t *bytes;
    size_t len;
    uint8_t *jsonOut;
    size_t jsonLen;
    char ebuf[256];
    int rc;
} GMInspectAirJob;

static void *gm_inspect_air_job_fn(void *arg) {
    GMInspectAirJob *j = (GMInspectAirJob *)arg;
    j->rc = j->xl->inspect_air(j->bytes, j->len, &j->jsonOut, &j->jsonLen, j->ebuf, sizeof(j->ebuf));
    return NULL;
}

GARNET_INTERNAL BOOL rdna4x_list_exported_symbols_for_module(
    const uint8_t *bytes, size_t len, uint32_t payloadKind,
    NSArray<NSString *> **outSymbols, NSError **err) {
    (void)payloadKind;
    if (outSymbols) *outSymbols = @[];
    if (!bytes || !len) return NO;
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(err);
    if (!xl || !xl->inspect_air) return NO;

    GMInspectAirJob job;
    memset(&job, 0, sizeof(job));
    job.xl = xl;
    job.bytes = bytes;
    job.len = len;
    job.rc = -1;
    (void)rdna4x_run_on_worker_stack(gm_inspect_air_job_fn, &job);
    if (job.rc != 0) {
        if (job.jsonOut && xl->freep) xl->freep(job.jsonOut, job.jsonLen);
        rdna4x_translation_error(err, [NSString stringWithUTF8String:job.ebuf[0] ? job.ebuf : "inspect_air failed"]);
        return NO;
    }
    if (job.jsonOut && job.jsonLen && outSymbols) {
        NSData *jd = [NSData dataWithBytes:job.jsonOut length:job.jsonLen];
        id parsed = [NSJSONSerialization JSONObjectWithData:jd options:0 error:NULL];
        if ([parsed isKindOfClass:NSDictionary.class]) {
            if ([parsed[@"symbols"] isKindOfClass:NSArray.class]) {
                *outSymbols = parsed[@"symbols"];
            } else if ([parsed[@"entries"] isKindOfClass:NSArray.class]) {
                NSMutableArray<NSString *> *syms = [NSMutableArray array];
                for (id e in (NSArray *)parsed[@"entries"]) {
                    if ([e isKindOfClass:NSDictionary.class] && [e[@"name"] isKindOfClass:NSString.class]) {
                        [syms addObject:e[@"name"]];
                    }
                }
                *outSymbols = syms;
            }
        }
    }
    if (job.jsonOut && xl->freep) xl->freep(job.jsonOut, job.jsonLen);
    return YES;
}

/* ---- ABI v4 AIR Reflection Classes ---- */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

@interface RDNA4AirPointerType : MTLPointerType {
    MTLDataType _elemType;
    MTLArgumentAccess _access;
    NSUInteger _align;
    NSUInteger _dataSize;
}
- (instancetype)initWithElementType:(MTLDataType)elemType access:(MTLArgumentAccess)access
                          alignment:(NSUInteger)align dataSize:(NSUInteger)dataSize;
@end

@implementation RDNA4AirPointerType
- (instancetype)initWithElementType:(MTLDataType)elemType access:(MTLArgumentAccess)access
                          alignment:(NSUInteger)align dataSize:(NSUInteger)dataSize {
    self = [super init];
    if (!self) return nil;
    _elemType = elemType;
    _access = access;
    _align = align ?: 1u;
    _dataSize = dataSize;
    return self;
}
- (MTLDataType)dataType { return MTLDataTypePointer; }
- (MTLDataType)elementType { return _elemType; }
- (MTLArgumentAccess)access { return _access; }
- (NSUInteger)alignment { return _align; }
- (NSUInteger)dataSize { return _dataSize; }
- (BOOL)elementIsArgumentBuffer { return NO; }
- (MTLStructType *)elementStructType { return nil; }
- (MTLArrayType *)elementArrayType { return nil; }
RDNA4_DNR(RDNA4AirPointerType)
@end

@interface RDNA4AirArgument : MTLArgument {
    NSString *_argName;
    MTLArgumentType _argType;
    MTLArgumentAccess _argAccess;
    NSUInteger _argIndex;
    BOOL _argActive;
    NSUInteger _argArrayLen;
    MTLDataType _argBufDataType;
    NSUInteger _argBufAlign;
    NSUInteger _argBufSize;
    RDNA4AirPointerType *_argBufPtr;
    MTLTextureType _argTexType;
    MTLDataType _argTexDataType;
    BOOL _argIsDepth;
}
- (instancetype)initWithName:(NSString *)nm type:(MTLArgumentType)tp access:(MTLArgumentAccess)ac
                       index:(NSUInteger)ix active:(BOOL)act arrayLength:(NSUInteger)alen
                 bufDataType:(MTLDataType)bdt bufAlign:(NSUInteger)bal bufSize:(NSUInteger)bsz
                     texType:(MTLTextureType)tt texDataType:(MTLDataType)tdt isDepth:(BOOL)dep;
@end

@implementation RDNA4AirArgument
- (instancetype)initWithName:(NSString *)nm type:(MTLArgumentType)tp access:(MTLArgumentAccess)ac
                       index:(NSUInteger)ix active:(BOOL)act arrayLength:(NSUInteger)alen
                 bufDataType:(MTLDataType)bdt bufAlign:(NSUInteger)bal bufSize:(NSUInteger)bsz
                     texType:(MTLTextureType)tt texDataType:(MTLDataType)tdt isDepth:(BOOL)dep {
    self = [super init];
    if (!self) return nil;
    _argName = [nm copy] ?: @"";
    _argType = tp;
    _argAccess = ac;
    _argIndex = ix;
    _argActive = act;
    _argArrayLen = alen ?: 1u;
    _argBufDataType = bdt;
    _argBufAlign = bal;
    _argBufSize = bsz;
    if (tp == MTLArgumentTypeBuffer) {
        _argBufPtr = [[RDNA4AirPointerType alloc] initWithElementType:bdt access:ac
                                                            alignment:bal dataSize:bsz];
    }
    _argTexType = tt;
    _argTexDataType = tdt;
    _argIsDepth = dep;
    return self;
}
- (NSString *)name { return _argName; }
- (MTLArgumentType)type { return _argType; }
- (MTLArgumentAccess)access { return _argAccess; }
- (NSUInteger)index { return _argIndex; }
- (BOOL)isActive { return _argActive; }
- (BOOL)isUsed { return _argActive; }
- (BOOL)isArgument { return YES; }
- (BOOL)isArray {
    return (_argTexType == MTLTextureType1DArray ||
            _argTexType == MTLTextureType2DArray ||
            _argTexType == MTLTextureType2DMultisampleArray ||
            _argTexType == MTLTextureTypeCubeArray) ? YES : NO;
}
- (NSUInteger)arrayLength { return _argArrayLen; }
- (MTLDataType)bufferDataType { return _argBufDataType; }
- (NSUInteger)bufferAlignment { return _argBufAlign; }
- (NSUInteger)bufferDataSize { return _argBufSize; }
- (MTLStructType *)bufferStructType { return nil; }
- (MTLPointerType *)bufferPointerType { return _argBufPtr; }
- (MTLDataType)bufferIndirectArgumentType { return MTLDataTypeNone; }
- (MTLTextureType)textureType { return _argTexType; }
- (MTLDataType)textureDataType { return _argTexDataType; }
- (BOOL)isDepthTexture { return _argIsDepth; }
- (NSUInteger)threadgroupMemoryAlignment { return _argBufAlign; }
- (NSUInteger)threadgroupMemoryDataSize { return _argBufSize; }
- (NSUInteger)indirectConstantAlignment { return 0u; }
- (NSUInteger)indirectConstantDataSize { return 0u; }
- (MTLDataType)indirectConstantDataType { return MTLDataTypeNone; }
- (NSUInteger)imageblockDataSize { return 0u; }
- (MTLStructType *)imageblockMasterStructMembers { return nil; }
- (NSUInteger)objectPayloadAlignment { return 0u; }
- (NSUInteger)objectPayloadDataSize { return 0u; }
RDNA4_DNR(RDNA4AirArgument)
@end

@interface RDNA4AirRenderPipelineReflection : MTLRenderPipelineReflection {
    NSArray<MTLArgument *> *_vArgs;
    NSArray<MTLArgument *> *_fArgs;
}
- (instancetype)initWithVertexArguments:(NSArray<MTLArgument *> *)va
                      fragmentArguments:(NSArray<MTLArgument *> *)fa;
@end

@implementation RDNA4AirRenderPipelineReflection
- (instancetype)initWithVertexArguments:(NSArray<MTLArgument *> *)va
                      fragmentArguments:(NSArray<MTLArgument *> *)fa {
    self = [super init];
    if (!self) return nil;
    _vArgs = [va copy] ?: @[];
    _fArgs = [fa copy] ?: @[];
    return self;
}
- (NSArray<MTLArgument *> *)vertexArguments { return _vArgs; }
- (NSArray<MTLArgument *> *)fragmentArguments { return _fArgs; }
- (NSArray<MTLArgument *> *)vertexBuiltInArguments { return @[]; }
- (NSArray<MTLArgument *> *)fragmentBuiltInArguments { return @[]; }
- (NSArray<MTLArgument *> *)tileArguments { return @[]; }
- (NSArray<MTLArgument *> *)objectArguments { return @[]; }
- (NSArray<MTLArgument *> *)meshArguments { return @[]; }
- (NSArray<id<MTLBinding>> *)vertexBindings API_AVAILABLE(macos(13.0)) { return (NSArray<id<MTLBinding>> *)_vArgs; }
- (NSArray<id<MTLBinding>> *)fragmentBindings API_AVAILABLE(macos(13.0)) { return (NSArray<id<MTLBinding>> *)_fArgs; }
- (NSArray<id<MTLBinding>> *)tileBindings API_AVAILABLE(macos(13.0)) { return @[]; }
- (NSArray<id<MTLBinding>> *)objectBindings API_AVAILABLE(macos(13.0)) { return @[]; }
- (NSArray<id<MTLBinding>> *)meshBindings API_AVAILABLE(macos(13.0)) { return @[]; }
- (NSUInteger)postVertexDumpStride { return 0u; }
- (NSArray *)postVertexDumpElements { return @[]; }
- (NSArray *)inferredInputs { return @[]; }
- (NSArray *)constantSamplerUniqueIdentifiers { return @[]; }
- (NSArray *)constantSamplerDescriptors { return @[]; }
- (NSDictionary *)performanceStatistics { return nil; }
- (GMReflectionFlags)usageFlags { GMReflectionFlags f = { 0 }; return f; }
- (NSData *)vertexPluginReturnData { return nil; }
- (NSData *)fragmentPluginReturnData { return nil; }
- (NSData *)meshPluginReturnData { return nil; }
- (NSData *)objectPluginReturnData { return nil; }
- (NSData *)pluginReturnData { return nil; }
RDNA4_DNR(RDNA4AirRenderPipelineReflection)
@end

@interface RDNA4AirComputePipelineReflection : MTLComputePipelineReflection {
    NSArray<MTLArgument *> *_cArgs;
}
- (instancetype)initWithArguments:(NSArray<MTLArgument *> *)args;
@end

@implementation RDNA4AirComputePipelineReflection
- (instancetype)initWithArguments:(NSArray<MTLArgument *> *)args {
    self = [super init];
    if (!self) return nil;
    _cArgs = [args copy] ?: @[];
    return self;
}
- (NSArray<MTLArgument *> *)arguments { return _cArgs; }
- (NSArray<MTLArgument *> *)builtInArguments { return @[]; }
- (NSArray<id<MTLBinding>> *)bindings API_AVAILABLE(macos(13.0)) { return (NSArray<id<MTLBinding>> *)_cArgs; }
- (NSArray *)constantSamplerUniqueIdentifiers { return @[]; }
- (NSArray *)constantSamplerDescriptors { return @[]; }
- (NSDictionary *)performanceStatistics { return nil; }
- (GMReflectionFlags)usageFlags { GMReflectionFlags f = { 0 }; return f; }
- (NSData *)pluginReturnData { return nil; }
RDNA4_DNR(RDNA4AirComputePipelineReflection)
@end

static MTLDataType gm_glir_to_mtl_dtype(garnet_glir_data_type_t dt) {
    switch (dt) {
    case GARNET_GLIR_DTYPE_STRUCT: return MTLDataTypeStruct;
    case GARNET_GLIR_DTYPE_FLOAT:  return MTLDataTypeFloat;
    case GARNET_GLIR_DTYPE_FLOAT2: return MTLDataTypeFloat2;
    case GARNET_GLIR_DTYPE_FLOAT3: return MTLDataTypeFloat3;
    case GARNET_GLIR_DTYPE_FLOAT4: return MTLDataTypeFloat4;
    case GARNET_GLIR_DTYPE_HALF:   return MTLDataTypeHalf;
    case GARNET_GLIR_DTYPE_HALF2:  return MTLDataTypeHalf2;
    case GARNET_GLIR_DTYPE_HALF3:  return MTLDataTypeHalf3;
    case GARNET_GLIR_DTYPE_HALF4:  return MTLDataTypeHalf4;
    case GARNET_GLIR_DTYPE_INT:    return MTLDataTypeInt;
    case GARNET_GLIR_DTYPE_INT2:   return MTLDataTypeInt2;
    case GARNET_GLIR_DTYPE_INT3:   return MTLDataTypeInt3;
    case GARNET_GLIR_DTYPE_INT4:   return MTLDataTypeInt4;
    case GARNET_GLIR_DTYPE_UINT:   return MTLDataTypeUInt;
    case GARNET_GLIR_DTYPE_UINT2:  return MTLDataTypeUInt2;
    case GARNET_GLIR_DTYPE_UINT3:  return MTLDataTypeUInt3;
    case GARNET_GLIR_DTYPE_UINT4:  return MTLDataTypeUInt4;
    case GARNET_GLIR_DTYPE_SHORT:  return MTLDataTypeShort;
    case GARNET_GLIR_DTYPE_USHORT: return MTLDataTypeUShort;
    case GARNET_GLIR_DTYPE_CHAR:   return MTLDataTypeChar;
    case GARNET_GLIR_DTYPE_UCHAR:  return MTLDataTypeUChar;
    default:                       return MTLDataTypeNone;
    }
}

static MTLTextureType gm_glir_to_mtl_textype(garnet_glir_tex_type_t tt) {
    switch (tt) {
    case GARNET_GLIR_TEX_1D:          return MTLTextureType1D;
    case GARNET_GLIR_TEX_1D_ARRAY:    return MTLTextureType1DArray;
    case GARNET_GLIR_TEX_2D_ARRAY:    return MTLTextureType2DArray;
    case GARNET_GLIR_TEX_2D_MS:       return MTLTextureType2DMultisample;
    case GARNET_GLIR_TEX_CUBE:        return MTLTextureTypeCube;
    case GARNET_GLIR_TEX_CUBE_ARRAY:  return MTLTextureTypeCubeArray;
    case GARNET_GLIR_TEX_3D:          return MTLTextureType3D;
    case GARNET_GLIR_TEX_2D_MS_ARRAY: return MTLTextureType2DMultisampleArray;
    case GARNET_GLIR_TEX_BUFFER:      return MTLTextureTypeTextureBuffer;
    default:                          return MTLTextureType2D;
    }
}

static MTLArgumentAccess gm_glir_to_mtl_access(garnet_glir_access_t a) {
    switch (a) {
    case GARNET_GLIR_ACCESS_READ_WRITE: return MTLArgumentAccessReadWrite;
    case GARNET_GLIR_ACCESS_WRITE:      return MTLArgumentAccessWriteOnly;
    default:                            return MTLArgumentAccessReadOnly;
    }
}

static NSArray<MTLArgument *> *gm_air_inspect_arguments(id<MTLFunction> fn, NSError **err) {
    if (!fn) return @[];
    pthread_mutex_lock(&g_glirMu);
    id cached = objc_getAssociatedObject(fn, &g_glirReflKey);
    pthread_mutex_unlock(&g_glirMu);
    if ([cached isKindOfClass:NSArray.class]) return (NSArray<MTLArgument *> *)cached;

    NSData *air = rdna4_fn_bitcode_data(fn);
    if (!air.length || !garnet_glir_has_standard_air_magic(air.bytes, air.length)) {
        if (err) *err = rdna4_err(102, @"AIR bitcode unavailable for pipeline reflection");
        return nil;
    }
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(err);
    if (!xl || !xl->inspect_air) return nil;

    GMInspectAirJob job;
    memset(&job, 0, sizeof(job));
    job.xl = xl;
    job.bytes = (const uint8_t *)air.bytes;
    job.len = air.length;
    job.rc = -1;
    (void)rdna4x_run_on_worker_stack(gm_inspect_air_job_fn, &job);
    if (job.rc != 0 || !job.jsonOut || !job.jsonLen) {
        if (job.jsonOut && xl->freep) xl->freep(job.jsonOut, job.jsonLen);
        if (err) *err = rdna4_err(102, [NSString stringWithUTF8String:job.ebuf[0] ? job.ebuf : "inspect_air reflection failed"]);
        return nil;
    }
    NSData *jd = [NSData dataWithBytes:job.jsonOut length:job.jsonLen];
    xl->freep(job.jsonOut, job.jsonLen);

    id root = [NSJSONSerialization JSONObjectWithData:jd options:0 error:NULL];
    if (![root isKindOfClass:NSDictionary.class] || ![root[@"entries"] isKindOfClass:NSArray.class]) {
        if (err) *err = rdna4_err(102, @"malformed AIR reflection JSON");
        return nil;
    }

    NSString *want = [fn respondsToSelector:@selector(name)] ? fn.name : nil;
    NSArray *entries = (NSArray *)root[@"entries"];
    NSDictionary *chosen = nil;
    for (id item in entries) {
        if (![item isKindOfClass:NSDictionary.class]) continue;
        NSDictionary *ed = (NSDictionary *)item;
        if (want.length && [ed[@"name"] isKindOfClass:NSString.class] && [ed[@"name"] isEqualToString:want]) {
            chosen = ed;
            break;
        }
        if (!chosen && entries.count == 1u) chosen = ed;
    }
    if (!chosen || ![chosen[@"arguments"] isKindOfClass:NSArray.class]) {
        return @[];
    }

    NSMutableArray<MTLArgument *> *args = [NSMutableArray array];
    for (id rawArg in (NSArray *)chosen[@"arguments"]) {
        if (![rawArg isKindOfClass:NSDictionary.class]) continue;
        NSDictionary *ad = (NSDictionary *)rawArg;
        NSString *ks = [ad[@"kind"] isKindOfClass:NSString.class] ? ad[@"kind"] : nil;
        MTLArgumentType mtlType;
        switch (garnet_glir_parse_arg_kind(ks.UTF8String)) {
        case GARNET_GLIR_ARG_BUFFER:      mtlType = MTLArgumentTypeBuffer; break;
        case GARNET_GLIR_ARG_TEXTURE:     mtlType = MTLArgumentTypeTexture; break;
        case GARNET_GLIR_ARG_SAMPLER:     mtlType = MTLArgumentTypeSampler; break;
        case GARNET_GLIR_ARG_THREADGROUP: mtlType = MTLArgumentTypeThreadgroupMemory; break;
        default: continue;
        }
        NSString *nm = [ad[@"name"] isKindOfClass:NSString.class] ? ad[@"name"] : @"";
        NSString *accStr = [ad[@"access"] isKindOfClass:NSString.class] ? ad[@"access"] : nil;
        NSString *bdtStr = [ad[@"buffer_data_type"] isKindOfClass:NSString.class] ? ad[@"buffer_data_type"] : nil;
        NSString *ttStr  = [ad[@"texture_type"] isKindOfClass:NSString.class] ? ad[@"texture_type"] : nil;
        NSString *tdtStr = [ad[@"texture_data_type"] isKindOfClass:NSString.class] ? ad[@"texture_data_type"] : nil;
        NSUInteger ix   = [ad[@"index"] respondsToSelector:@selector(unsignedIntegerValue)] ? [ad[@"index"] unsignedIntegerValue] : 0u;
        NSUInteger alen = [ad[@"array_length"] respondsToSelector:@selector(unsignedIntegerValue)] ? [ad[@"array_length"] unsignedIntegerValue] : 1u;
        BOOL act        = [ad[@"active"] respondsToSelector:@selector(boolValue)] ? [ad[@"active"] boolValue] : YES;
        NSUInteger bal  = [ad[@"buffer_alignment"] respondsToSelector:@selector(unsignedIntegerValue)] ? [ad[@"buffer_alignment"] unsignedIntegerValue] : 0u;
        NSUInteger bsz  = [ad[@"buffer_data_size"] respondsToSelector:@selector(unsignedIntegerValue)] ? [ad[@"buffer_data_size"] unsignedIntegerValue] : 0u;
        BOOL isDep      = [ad[@"is_depth_texture"] respondsToSelector:@selector(boolValue)] ? [ad[@"is_depth_texture"] boolValue] : NO;

        RDNA4AirArgument *a = [[RDNA4AirArgument alloc]
            initWithName:nm type:mtlType access:gm_glir_to_mtl_access(garnet_glir_parse_access(accStr.UTF8String))
                   index:ix active:act arrayLength:alen
             bufDataType:gm_glir_to_mtl_dtype(garnet_glir_parse_data_type(bdtStr.UTF8String))
                bufAlign:bal bufSize:bsz
                 texType:gm_glir_to_mtl_textype(garnet_glir_parse_tex_type(ttStr.UTF8String))
             texDataType:gm_glir_to_mtl_dtype(garnet_glir_parse_data_type(tdtStr.UTF8String))
                 isDepth:isDep];
        if (a) [args addObject:a];
    }

    NSArray<MTLArgument *> *result = [args copy];
    pthread_mutex_lock(&g_glirMu);
    objc_setAssociatedObject(fn, &g_glirReflKey, result, OBJC_ASSOCIATION_RETAIN);
    pthread_mutex_unlock(&g_glirMu);
    return result;
}

GARNET_INTERNAL MTLRenderPipelineReflection *rdna4_glir_render_reflection(id vfn, id ffn, NSError **err) {
    NSArray<MTLArgument *> *va = gm_air_inspect_arguments(vfn, err);
    if (!va) return nil;
    NSArray<MTLArgument *> *fa = ffn ? gm_air_inspect_arguments(ffn, err) : @[];
    if (ffn && !fa) return nil;
    return [[RDNA4AirRenderPipelineReflection alloc] initWithVertexArguments:va fragmentArguments:fa];
}

GARNET_INTERNAL MTLComputePipelineReflection *rdna4_glir_compute_reflection_ex(id cfn, BOOL openCLMode, NSError **err) {
    NSArray<MTLArgument *> *ca = gm_air_inspect_arguments(cfn, err);
    if (!ca) return nil;
    if (!openCLMode) {
        return [[RDNA4AirComputePipelineReflection alloc] initWithArguments:ca];
    }
    size_t hiddenCount = 0u;
    const garnet_opencl_hidden_buf_t *hidden = garnet_opencl_hidden_bufs(&hiddenCount);
    NSMutableArray<MTLArgument *> *oclArgs = [NSMutableArray arrayWithCapacity:ca.count + hiddenCount];
    for (size_t i = 0u; i < hiddenCount; ++i) {
        RDNA4AirArgument *ha = [[RDNA4AirArgument alloc]
            initWithName:[NSString stringWithUTF8String:hidden[i].name]
                    type:MTLArgumentTypeBuffer
                  access:gm_glir_to_mtl_access(hidden[i].access)
                   index:(NSUInteger)hidden[i].index
                  active:YES
             arrayLength:1u
             bufDataType:gm_glir_to_mtl_dtype(hidden[i].data_type)
                bufAlign:(NSUInteger)hidden[i].align
                 bufSize:(NSUInteger)hidden[i].data_size
                 texType:MTLTextureType2D
             texDataType:MTLDataTypeNone
                 isDepth:NO];
        if (ha) [oclArgs addObject:ha];
    }
    for (MTLArgument *a in ca) {
        if (a.type == MTLArgumentTypeBuffer) {
            NSUInteger shifted = (NSUInteger)garnet_opencl_map_arg_index(
                GARNET_GLIR_ARG_BUFFER, (uint32_t)a.index, 1);
            RDNA4AirArgument *sa = [[RDNA4AirArgument alloc]
                initWithName:(a.name ?: @"")
                        type:a.type
                      access:a.access
                       index:shifted
                      active:a.active
                 arrayLength:a.arrayLength
                 bufDataType:a.bufferDataType
                    bufAlign:a.bufferAlignment
                     bufSize:a.bufferDataSize
                     texType:a.textureType
                 texDataType:a.textureDataType
                     isDepth:a.isDepthTexture];
            if (sa) [oclArgs addObject:sa];
        } else {
            [oclArgs addObject:a];
        }
    }
    return [[RDNA4AirComputePipelineReflection alloc] initWithArguments:[oclArgs copy]];
}

GARNET_INTERNAL MTLComputePipelineReflection *rdna4_glir_compute_reflection(id cfn, NSError **err) {
    return rdna4_glir_compute_reflection_ex(cfn, NO, err);
}

#pragma clang diagnostic pop

GARNET_INTERNAL BOOL rdna4x_parse_vft_from_meta(NSDictionary *meta, rdna4vft_reflection_t *outVft, NSError **err) {
    if (outVft) memset(outVft, 0, sizeof(*outVft));
    if (!meta || !outVft) return YES;
    NSData *json = [NSJSONSerialization dataWithJSONObject:meta options:0 error:err];
    if (!json) return NO;
    return rdna4vft_parse_reflection_json((const char *)json.bytes, json.length, outVft) == 0;
}

/* ---- Stage, Matmul2D, and Render-Pair ABI v4 Translation Workers ---- */
static NSData *gm_linked_mod_bytes(NSDictionary *m) {
    if (![m isKindOfClass:NSDictionary.class]) return nil;
    if ([m[@"bytes"] isKindOfClass:NSData.class]) return m[@"bytes"];
    if ([m[@"data"] isKindOfClass:NSData.class]) return m[@"data"];
    if ([m[@"bc"] isKindOfClass:NSData.class]) return m[@"bc"];
    return nil;
}

static NSString *gm_linked_mod_sym(NSDictionary *m) {
    if (![m isKindOfClass:NSDictionary.class]) return @"";
    if ([m[@"symbol"] isKindOfClass:NSString.class]) return m[@"symbol"];
    if ([m[@"name"] isKindOfClass:NSString.class]) return m[@"name"];
    if ([m[@"install_name"] isKindOfClass:NSString.class]) return m[@"install_name"];
    return @"";
}

static BOOL gm_pack_linked_array(RDNA4LinkCtx *lctx,
                                 rdna4x_v4_linked_t **arrOut, size_t *countOut,
                                 NSError **err) {
    *arrOut = NULL;
    *countOut = 0u;
    if (!lctx) return YES;
    NSUInteger totalMods = lctx->deps.count + lctx->dynlibs.count + lctx->intersectionFns.count;
    if (!totalMods) return YES;
    if (totalMods > 512u) {
        rdna4x_translation_error(err, @"binaryFunction modules or total size exceeds limit");
        return NO;
    }
    rdna4x_v4_linked_t *arr = (rdna4x_v4_linked_t *)calloc(totalMods, sizeof(*arr));
    if (!arr) {
        rdna4x_translation_error(err, @"out of memory preparing ABI v4 linked modules");
        return NO;
    }
    size_t pos = 0u;
    size_t totalBytes = 0u;
    // Keep deps first, intersectionFns next, and dynlibs last so variable-symbol dynlibs never
    // shift metal2vulkan FunctionHandle numbering (FIRST=2 + deps + idx) for linked IFT handles.
    NSArray *lists[3] = { lctx->deps, lctx->intersectionFns, lctx->dynlibs };
    for (int li = 0; li < 3; ++li) {
        for (NSDictionary *m in lists[li]) {
            NSData *b = gm_linked_mod_bytes(m);
            if (!b.length) continue;
            totalBytes += b.length;
            if (totalBytes > GM_XLATE_MAX_AIR) {
                free(arr);
                rdna4x_translation_error(err, @"binaryFunction modules or total size exceeds limit");
                return NO;
            }
            NSString *sym = gm_linked_mod_sym(m);
            arr[pos].symbol = (const uint8_t *)sym.UTF8String;
            arr[pos].symbol_len = strlen(sym.UTF8String);
            arr[pos].air = (const uint8_t *)b.bytes;
            arr[pos].air_len = b.length;
            pos++;
        }
    }
    *arrOut = arr;
    *countOut = pos;
    return YES;
}

GARNET_INTERNAL void rdna4_rt_fill_ift_from_link_ctx(id<MTLFunction> fn, rdna4rtr_reflection_t *out) {
    if (!fn || !out || out->ift.present) return;
    RDNA4LinkCtx *lctx = rdna4_lk_for(fn);
    if (!lctx || !lctx->intersectionFns.count) return;
    uint32_t depHandleCount = 0u;
    for (NSDictionary *m in lctx->deps) {
        if (gm_linked_mod_bytes(m).length) depHandleCount++;
    }
    const NSUInteger rawIftCount = lctx->intersectionFns.count;
    if (rawIftCount > RDNA4RTR_MAX_IFT_HANDLES) return;
    rdna4rtr_ift_handle_entry_t *entries =
        (rdna4rtr_ift_handle_entry_t *)calloc(rawIftCount, sizeof(*entries));
    if (!entries) return;
    uint32_t n = 0u;
    uint32_t maxHid = 0u;
    uint32_t nextHid = RDNA4RTR_IFT_M2V_FIRST_FUNC + depHandleCount;
    for (NSDictionary *m in lctx->intersectionFns) {
        if (!gm_linked_mod_bytes(m).length) continue;
        NSString *sym = gm_linked_mod_sym(m);
        if (!sym.length || nextHid > RDNA4RTR_MAX_IFT_HANDLES) {
            nextHid++;
            continue;
        }
        char *dup = strdup(sym.UTF8String);
        if (!dup) {
            for (uint32_t k = 0; k < n; ++k) free(entries[k].symbol);
            free(entries);
            return;
        }
        entries[n++] = (rdna4rtr_ift_handle_entry_t){
            .handle_id = nextHid,
            .kind = RDNA4RTR_IFT_KIND_BOUNDING_BOX,
            .symbol = dup,
        };
        if (nextHid > maxHid) maxHid = nextHid;
        nextHid++;
    }
    if (!n) {
        free(entries);
        return;
    }
    out->ift.present = 1u;
    out->ift.abi_version = RDNA4RTR_IFT_ABI_VERSION_M2V;
    out->ift.header_words = RDNA4RTR_IFT_HEADER_WORDS_M2V;
    out->ift.max_handle_id = maxHid;
    out->ift.handle_count = n;
    out->ift.handles = entries;
}

typedef struct {
    const rdna4x_v4_xlib *xl;
    const char *cacheDir;
    const char *sha;
    const uint8_t *air;
    size_t airLen;
    const char *entry;
    const rdna4x_v4_linked_t *linked;
    size_t nlinked;
    const rdna4x_v4_device_profile_t *prof;
    const rdna4x_v4_compile_options_t *copts;
    uint8_t *outSpv;
    size_t outSpvLen;
    uint8_t *outMeta;
    size_t outMetaLen;
    char ebuf[256];
    int rc;
} GMXlateStageJob;

static void gm_xlate_stage_job_free_out(GMXlateStageJob *j) {
    if (!j) return;
    free(j->outSpv);
    free(j->outMeta);
    j->outSpv = NULL;
    j->outSpvLen = 0u;
    j->outMeta = NULL;
    j->outMetaLen = 0u;
}

static BOOL gm_xlate_stage_job_take_nsdata(GMXlateStageJob *j, NSString *sha,
                                           NSData **spvOut, NSData **metaDataOut,
                                           NSDictionary **metaOut, NSError **err) {
    NSData *spvData = nil;
    NSData *metaData = nil;
    if (j && j->outSpv && j->outSpvLen >= 20u) {
        spvData = [NSData dataWithBytesNoCopy:j->outSpv length:j->outSpvLen freeWhenDone:YES];
        j->outSpv = NULL;
        j->outSpvLen = 0u;
        if (j->outMeta && j->outMetaLen > 0u) {
            metaData = [NSData dataWithBytesNoCopy:j->outMeta length:j->outMetaLen freeWhenDone:YES];
            j->outMeta = NULL;
            j->outMetaLen = 0u;
        } else {
            free(j->outMeta);
            j->outMeta = NULL;
            j->outMetaLen = 0u;
        }
        if (metaDataOut) *metaDataOut = metaData;
        if (metaOut) {
            *metaOut = nil;
            if (metaData.length) {
                id parsed = [NSJSONSerialization JSONObjectWithData:metaData options:0 error:NULL];
                if ([parsed isKindOfClass:NSDictionary.class]) *metaOut = (NSDictionary *)parsed;
            }
        }
        if (spvOut) *spvOut = spvData;
        return YES;
    }
    gm_xlate_stage_job_free_out(j);
    spvData = rdna4_spv_lookup_raw(sha, NULL, 0u, NULL, NULL, metaDataOut, metaOut);
    if (!spvData) {
        rdna4x_translation_error(err, @"ABI v4 translation output missing from cache");
        return NO;
    }
    if (spvOut) *spvOut = spvData;
    return YES;
}

static int gm_v4_mod_create_cb(const uint8_t *air, size_t air_len, void **out_handle,
                               char *err, size_t err_cap, void *user_ctx) {
    const rdna4x_v4_xlib *xl = (const rdna4x_v4_xlib *)user_ctx;
    if (!xl || !xl->module_create || !out_handle) return -1;
    rdna4x_v4_module_t *mod = NULL;
    int rc = xl->module_create(air, air_len, &mod, err, err_cap);
    if (rc != 0 || !mod) return rc ? rc : -1;
    *out_handle = mod;
    return 0;
}

static void gm_v4_mod_destroy_cb(void *handle, void *user_ctx) {
    const rdna4x_v4_xlib *xl = (const rdna4x_v4_xlib *)user_ctx;
    if (xl && xl->module_destroy && handle) {
        xl->module_destroy((rdna4x_v4_module_t *)handle);
    }
}

static int gm_v4_acquire_air_module(const rdna4x_v4_xlib *xl,
                                    const uint8_t *air, size_t air_len,
                                    gm_xlate_mod_lease_t *out_lease,
                                    char *err, size_t err_cap) {
    char sha[65];
    gm_sha256_hex(air, air_len, sha);
    return gm_xlate_modpool_acquire(&RDNA4R.xlateCtx.modpool, sha, air, air_len,
                                    gm_v4_mod_create_cb, gm_v4_mod_destroy_cb,
                                    (void *)xl, out_lease, err, err_cap);
}

static void *gm_xlate_stage_job_fn(void *arg) {
    GMXlateStageJob *j = (GMXlateStageJob *)arg;
    gm_xlate_stage_job_free_out(j);
    if (RDNA4R.xlateCtx.modpool.initialized && j->xl &&
        j->xl->module_create && j->xl->module_destroy && j->xl->translate_stage_modules &&
        j->xl->freep && j->air && j->airLen) {
        gm_xlate_mod_lease_t mainLease = { 0 };
        if (gm_v4_acquire_air_module(j->xl, j->air, j->airLen, &mainLease,
                                     j->ebuf, sizeof(j->ebuf)) == 0) {
            gm_xlate_mod_lease_t *depLeases = NULL;
            rdna4x_v4_linked_handle_t *depHandles = NULL;
            BOOL depsOk = YES;
            if (j->nlinked > 0u) {
                depLeases = (gm_xlate_mod_lease_t *)calloc(j->nlinked, sizeof(*depLeases));
                depHandles = (rdna4x_v4_linked_handle_t *)calloc(j->nlinked, sizeof(*depHandles));
                if (!depLeases || !depHandles) {
                    depsOk = NO;
                } else {
                    for (size_t i = 0u; i < j->nlinked; ++i) {
                        if (gm_v4_acquire_air_module(j->xl, j->linked[i].air, j->linked[i].air_len,
                                                     &depLeases[i], j->ebuf, sizeof(j->ebuf)) != 0) {
                            depsOk = NO;
                            break;
                        }
                        depHandles[i].symbol = j->linked[i].symbol;
                        depHandles[i].symbol_len = j->linked[i].symbol_len;
                        depHandles[i].module = (const rdna4x_v4_module_t *)depLeases[i].handle;
                    }
                }
            }
            if (depsOk) {
                uint8_t *spv = NULL, *meta = NULL;
                size_t spvLen = 0u, metaLen = 0u;
                j->rc = j->xl->translate_stage_modules(
                    (const rdna4x_v4_module_t *)mainLease.handle,
                    (const uint8_t *)j->entry, j->entry ? strlen(j->entry) : 0u,
                    depHandles, j->nlinked, j->prof, j->copts,
                    &spv, &spvLen, &meta, &metaLen, j->ebuf, sizeof(j->ebuf));
                if (j->rc == 0) {
                    j->rc = rdna4x_v4_copy_translated_output(
                        spv, spvLen, meta, metaLen,
                        &j->outSpv, &j->outSpvLen, &j->outMeta, &j->outMetaLen,
                        j->ebuf, sizeof(j->ebuf));
                    if (j->rc == 0) {
                        /* Best-effort write-through to disk + memcache; caller already owns outSpv. */
                        (void)rdna4x_v4_store_cache_entry(j->cacheDir, &RDNA4R.xlateCtx.memcache,
                                                          j->sha, spv, spvLen, meta, metaLen,
                                                          "v4-mod", NULL, 0u);
                    }
                }
                if (spv) j->xl->freep(spv, spvLen);
                if (meta) j->xl->freep(meta, metaLen);
            }
            if (depLeases) {
                for (size_t i = 0u; i < j->nlinked; ++i) {
                    gm_xlate_modpool_release(&RDNA4R.xlateCtx.modpool, &depLeases[i]);
                }
            }
            free(depLeases);
            free(depHandles);
            gm_xlate_modpool_release(&RDNA4R.xlateCtx.modpool, &mainLease);
            if (depsOk) return NULL;
        }
    }
    j->rc = rdna4x_v4_translate_stage_to_cache_out(
        j->xl, j->cacheDir, &RDNA4R.xlateCtx.memcache,
        j->sha, j->air, j->airLen, j->entry,
        j->linked, j->nlinked, j->prof, j->copts,
        &j->outSpv, &j->outSpvLen, &j->outMeta, &j->outMetaLen,
        j->ebuf, sizeof(j->ebuf));
    return NULL;
}

static void *gm_xlate_matmul2d_job_fn(void *arg) {
    GMXlateStageJob *j = (GMXlateStageJob *)arg;
    gm_xlate_stage_job_free_out(j);
    j->rc = rdna4x_v4_translate_matmul2d_to_cache_out(
        j->xl, j->cacheDir, &RDNA4R.xlateCtx.memcache,
        j->sha, j->air, j->airLen, j->entry, j->prof,
        &j->outSpv, &j->outSpvLen, &j->outMeta, &j->outMetaLen,
        j->ebuf, sizeof(j->ebuf));
    return NULL;
}

static BOOL rdna4x_v4_translate_worker(NSData *air, NSString *entry, NSString *sha,
                                       RDNA4LinkCtx *lctx, uint32_t optFlags,
                                       BOOL tryMatmul2d,
                                       NSData **spvOut, NSData **metaDataOut,
                                       NSDictionary **metaOut, NSError **err) {
    if (!air.length || !entry.length) return NO;
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(err);
    if (!xl) return NO;

    rdna4x_v4_linked_t *linkedArr = NULL;
    size_t nlinked = 0u;
    if (!gm_pack_linked_array(lctx, &linkedArr, &nlinked, err)) return NO;

    rdna4x_v4_device_profile_t prof = rdna4_v4_device_profile();
    rdna4x_v4_vertex_descriptor_t stageVdesc;
    memset(&stageVdesc, 0, sizeof(stageVdesc));
    const rdna4x_v4_vertex_descriptor_t *stageVdescPtr = NULL;
    if (lctx && lctx->hasStageInput &&
        (lctx->stageInputLayoutCount > 0u || lctx->stageInputAttrCount > 0u)) {
        stageVdesc.struct_size = (uint32_t)sizeof(stageVdesc);
        stageVdesc.layout_count = lctx->stageInputLayoutCount;
        stageVdesc.attribute_count = lctx->stageInputAttrCount;
        stageVdesc.reserved = lctx->stageInputReserved;
        if (stageVdesc.layout_count) stageVdesc.layouts = lctx->stageInputLayouts;
        if (stageVdesc.attribute_count) stageVdesc.attributes = lctx->stageInputAttrs;
        stageVdescPtr = &stageVdesc;
    }
    rdna4x_v4_compile_options_t copts;
    if (rdna4x_v4_init_stage_compile_options(&copts, optFlags, stageVdescPtr) != 0) {
        free(linkedArr);
        rdna4x_translation_error(err, @"invalid compute stageInputDescriptor compile options");
        return NO;
    }

    NSString *cacheDir = rdna4x_v4_user_dir();
    GMXlateStageJob job;
    memset(&job, 0, sizeof(job));
    job.xl = xl;
    job.cacheDir = cacheDir.UTF8String;
    job.sha = sha.UTF8String;
    job.air = (const uint8_t *)air.bytes;
    job.airLen = air.length;
    job.entry = entry.UTF8String;
    job.linked = linkedArr;
    job.nlinked = nlinked;
    job.prof = &prof;
    job.copts = &copts;
    job.rc = -1;

    if (tryMatmul2d && !copts.vertex_descriptor && nlinked == 0u && xl->translate_matmul2d &&
        (prof.feature_flags & RDNA4X_V4_FEAT_COOPERATIVE_MATRIX) != 0ull) {
        (void)rdna4x_run_on_worker_stack(gm_xlate_matmul2d_job_fn, &job);
    }
    if (job.rc != 0) {
        gm_xlate_stage_job_free_out(&job);
        job.ebuf[0] = '\0';
        (void)rdna4x_run_on_worker_stack(gm_xlate_stage_job_fn, &job);
    }
    free(linkedArr);

    if (job.rc != 0) {
        gm_xlate_stage_job_free_out(&job);
        rdna4x_translation_error(err, [NSString stringWithUTF8String:job.ebuf[0] ? job.ebuf : "ABI v4 translation failed"]);
        return NO;
    }

    return gm_xlate_stage_job_take_nsdata(&job, sha, spvOut, metaDataOut, metaOut, err);
}

GARNET_INTERNAL BOOL rdna4x_v4_translate_matmul2d(id<MTLFunction> fn,
                                                  NSData **spvOut, NSData **metaDataOut,
                                                  NSDictionary **metaOut, NSError **err) {
    if (!fn) return NO;
    NSData *air = rdna4_fn_bitcode_data(fn);
    if (!air.length) {
        rdna4x_translation_error(err, @"matmul2d kernel missing AIR bitcode");
        return NO;
    }
    NSString *sha = rdna4_fn_sha(fn);
    if (!spvOut && !metaDataOut && !metaOut &&
        gm_xlate_memcache_contains(&RDNA4R.xlateCtx.memcache, sha.UTF8String)) {
        return YES;
    }
    NSData *cached = rdna4_spv_lookup_raw(sha, NULL, 0u, NULL, NULL, metaDataOut, metaOut);
    if (cached) {
        if (spvOut) *spvOut = cached;
        return YES;
    }
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(err);
    if (!xl || !xl->translate_matmul2d) {
        rdna4x_translation_error(err, @"ABI v4 matmul2d translator entry point unavailable");
        return NO;
    }
    rdna4x_v4_device_profile_t prof = rdna4_v4_device_profile();
    NSString *cacheDir = rdna4x_v4_user_dir();
    GMXlateStageJob job;
    memset(&job, 0, sizeof(job));
    job.xl = xl;
    job.cacheDir = cacheDir.UTF8String;
    job.sha = sha.UTF8String;
    job.air = (const uint8_t *)air.bytes;
    job.airLen = air.length;
    job.entry = (fn.name ?: @"").UTF8String;
    job.prof = &prof;
    job.rc = -1;
    (void)rdna4x_run_on_worker_stack(gm_xlate_matmul2d_job_fn, &job);
    if (job.rc != 0) {
        gm_xlate_stage_job_free_out(&job);
        rdna4x_translation_error(err, [NSString stringWithUTF8String:job.ebuf[0] ? job.ebuf : "matmul2d translation failed"]);
        return NO;
    }
    return gm_xlate_stage_job_take_nsdata(&job, sha, spvOut, metaDataOut, metaOut, err);
}

/* ---- Background Metallib Pre-Translation with Foreground Preemption ---- */

typedef struct {
    char                       sha[65];
    uint32_t                   optFlags;
    uint8_t                    wantMatmul;
    uint8_t                    pad[3];
    rdna4x_v4_device_profile_t prof;
    uint32_t                   airLen;
    /* Followed immediately by airLen bytes of AIR bitcode. */
} GMPretranslatePayload;

static pthread_mutex_t g_prexlateMu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_prexlateDevRefs = 0u;

static BOOL gm_pretranslate_build_key(NSData *air, NSString *fnName,
                                      const rdna4x_v4_device_profile_t *prof,
                                      uint32_t optFlags,
                                      gm_pretranslate_key_t *outKey) {
    if (!air.length || !fnName.length || !prof || !outKey) return NO;
    const char *nm = fnName.UTF8String;
    if (!nm || !nm[0] || strlen(nm) >= sizeof(outKey->fn_name)) return NO;
    memset(outKey, 0, sizeof(*outKey));
    gm_sha256_hex(air.bytes, air.length, outKey->metallib_hash);
    snprintf(outKey->fn_name, sizeof(outKey->fn_name), "%s", nm);
    outKey->profile_fp = gm_pretranslate_hash_bytes(prof, sizeof(*prof));
    outKey->opt_mask = optFlags;
    return YES;
}

static int gm_pretranslate_work_cb(const gm_pretranslate_key_t *key,
                                   const void *payload,
                                   size_t payload_len,
                                   void *user_ctx,
                                   char *err,
                                   size_t err_cap) {
    (void)user_ctx;
    if (!key || !payload || payload_len < sizeof(GMPretranslatePayload)) {
        if (err && err_cap) snprintf(err, err_cap, "invalid pretranslate payload");
        return -EINVAL;
    }
    const GMPretranslatePayload *pl = (const GMPretranslatePayload *)payload;
    if (pl->airLen == 0u || (size_t)pl->airLen > payload_len - sizeof(GMPretranslatePayload)) {
        if (err && err_cap) snprintf(err, err_cap, "truncated pretranslate AIR payload");
        return -EINVAL;
    }
    if (gm_xlate_memcache_contains(&RDNA4R.xlateCtx.memcache, pl->sha)) {
        return 0;
    }
    const uint8_t *airBytes = (const uint8_t *)(pl + 1);
    @autoreleasepool {
        NSString *shaStr = [NSString stringWithUTF8String:pl->sha];
        if (shaStr.length == 64u &&
            rdna4_spv_lookup_raw(shaStr, NULL, 0u, NULL, NULL, NULL, NULL) != nil) {
            return 0;
        }
        NSError *xlErr = nil;
        const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(&xlErr);
        if (!xl) {
            if (err && err_cap) {
                snprintf(err, err_cap, "%s",
                         xlErr.localizedDescription.UTF8String ?: "ABI v4 translator unavailable");
            }
            return -ENODEV;
        }
        rdna4x_v4_compile_options_t copts;
        if (rdna4x_v4_init_stage_compile_options(&copts, pl->optFlags, NULL) != 0) {
            if (err && err_cap) snprintf(err, err_cap, "invalid pretranslate compile options");
            return -EINVAL;
        }
        NSString *cacheDir = rdna4x_v4_user_dir();
        GMXlateStageJob job;
        memset(&job, 0, sizeof(job));
        job.xl = xl;
        job.cacheDir = cacheDir.UTF8String;
        job.sha = pl->sha;
        job.air = airBytes;
        job.airLen = pl->airLen;
        job.entry = key->fn_name;
        job.prof = &pl->prof;
        job.copts = &copts;
        job.rc = -1;
        if (pl->wantMatmul && xl->translate_matmul2d &&
            (pl->prof.feature_flags & RDNA4X_V4_FEAT_COOPERATIVE_MATRIX) != 0ull) {
            (void)rdna4x_run_on_worker_stack(gm_xlate_matmul2d_job_fn, &job);
        }
        if (job.rc != 0) {
            gm_xlate_stage_job_free_out(&job);
            job.ebuf[0] = '\0';
            (void)rdna4x_run_on_worker_stack(gm_xlate_stage_job_fn, &job);
        }
        const int rc = job.rc;
        if (rc != 0 && err && err_cap) {
            snprintf(err, err_cap, "%s", job.ebuf[0] ? job.ebuf : "pretranslate failed");
        }
        gm_xlate_stage_job_free_out(&job);
        return rc;
    }
}

GARNET_INTERNAL void rdna4_pretranslate_retain_device(void) {
    pthread_mutex_lock(&g_prexlateMu);
    g_prexlateDevRefs++;
    if (!RDNA4R.pretranslate.initialized) {
        const bool enable = gm_pretranslate_should_enable(
            rdna4_is_ws() ? true : false,
            rdna4x_sandboxed() ? true : false,
            garnet_getenv("GARNET_PRETRANSLATE"));
        gm_pretranslate_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.enabled = enable;
        cfg.ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        cfg.max_queued = GM_PREXLATE_DEFAULT_MAX_QUEUE;
        cfg.max_entries = GM_PREXLATE_DEFAULT_MAX_TABLE;
        cfg.work_fn = gm_pretranslate_work_cb;
        (void)gm_pretranslate_init(&RDNA4R.pretranslate, &cfg);
    }
    pthread_mutex_unlock(&g_prexlateMu);
}

GARNET_INTERNAL void rdna4_pretranslate_release_device(void) {
    pthread_mutex_lock(&g_prexlateMu);
    if (g_prexlateDevRefs > 0u) g_prexlateDevRefs--;
    if (g_prexlateDevRefs == 0u && RDNA4R.pretranslate.initialized) {
        gm_pretranslate_destroy(&RDNA4R.pretranslate);
    }
    pthread_mutex_unlock(&g_prexlateMu);
}

GARNET_INTERNAL void rdna4_pretranslate_shutdown_all(void) {
    pthread_mutex_lock(&g_prexlateMu);
    g_prexlateDevRefs = 0u;
    if (RDNA4R.pretranslate.initialized) {
        gm_pretranslate_destroy(&RDNA4R.pretranslate);
    }
    pthread_mutex_unlock(&g_prexlateMu);
}

GARNET_INTERNAL void rdna4_pretranslate_enqueue_library(id<MTLLibrary> lib) {
    if (!lib || rdna4_is_ws() || rdna4x_sandboxed()) return;
    if (!RDNA4R.pretranslate.initialized || !RDNA4R.pretranslate.enabled) return;
    if (!RDNA4R.ok && !rdna4_radv_open(NULL)) return;
    if (![lib respondsToSelector:@selector(functionNames)]) return;
    NSArray<NSString *> *names = [lib functionNames];
    if (!names.count) return;

    const rdna4x_v4_device_profile_t prof = rdna4_v4_device_profile();
    for (NSString *name in names) {
        if (!name.length) continue;
        @autoreleasepool {
            id<MTLFunction> fn = [lib newFunctionWithName:name];
            if (!fn) continue;
            if (![fn respondsToSelector:@selector(functionType)] ||
                fn.functionType != MTLFunctionTypeKernel) {
                continue;
            }
            if ([fn respondsToSelector:@selector(functionConstantsDictionary)] &&
                fn.functionConstantsDictionary.count > 0u) {
                continue;
            }
            NSData *air = rdna4_fn_bitcode_data(fn);
            if (!air.length || air.length > GM_XLATE_MAX_AIR) continue;
            NSString *sha = rdna4_fn_sha(fn);
            if (sha.length != 64u) continue;
            if (gm_xlate_memcache_contains(&RDNA4R.xlateCtx.memcache, sha.UTF8String)) continue;

            BOOL wantMatmul = NO;
            const uint32_t optFlags = gm_v4_stage_opt_flags(fn, nil, air, &wantMatmul);
            gm_pretranslate_key_t pkey;
            if (!gm_pretranslate_build_key(air, name, &prof, optFlags, &pkey)) continue;

            const size_t totalLen = sizeof(GMPretranslatePayload) + air.length;
            GMPretranslatePayload *pl = (GMPretranslatePayload *)malloc(totalLen);
            if (!pl) break;
            memset(pl, 0, sizeof(*pl));
            memcpy(pl->sha, sha.UTF8String, 64u);
            pl->sha[64] = '\0';
            pl->optFlags = optFlags;
            pl->wantMatmul = wantMatmul ? 1u : 0u;
            pl->prof = prof;
            pl->airLen = (uint32_t)air.length;
            memcpy(pl + 1, air.bytes, air.length);

            const gm_pretranslate_enq_rc_t rc = gm_pretranslate_enqueue(
                &RDNA4R.pretranslate, &pkey, pl, totalLen);
            free(pl);
            if (rc == GM_PREXLATE_ENQ_FULL || rc == GM_PREXLATE_ENQ_DISABLED) {
                break;
            }
        }
    }
}

static BOOL gm_v4_translate_stage_cached(id<MTLFunction> fn, RDNA4LinkCtx *lctx,
                                         NSData **spvOut, NSData **metaDataOut,
                                         NSDictionary **metaOut, NSError **err) {
    if (lctx && lctx->linkageError) {
        if (err) *err = lctx->linkageError;
        return NO;
    }
    NSData *air = rdna4_fn_bitcode_data(fn);
    if (!air.length) {
        rdna4x_translation_error(err, @"function missing AIR bitcode");
        return NO;
    }
    NSString *sha = (lctx && lctx->lsha.length == 64u) ? lctx->lsha : rdna4_fn_sha(fn);
    if (sha.length != 64u) {
        rdna4x_translation_error(err, @"failed to compute stage cache key");
        return NO;
    }
    if (!spvOut && !metaDataOut && !metaOut &&
        gm_xlate_memcache_contains(&RDNA4R.xlateCtx.memcache, sha.UTF8String)) {
        return YES;
    }
    NSData *cached = rdna4_spv_lookup_raw(sha, NULL, 0u, NULL, NULL, metaDataOut, metaOut);
    if (cached) {
        if (spvOut) *spvOut = cached;
        return YES;
    }
    BOOL wantMatmul = NO;
    uint32_t rtOpts = gm_v4_stage_opt_flags(fn, lctx, air, &wantMatmul);
    if (!lctx && RDNA4R.pretranslate.initialized && RDNA4R.pretranslate.enabled) {
        const rdna4x_v4_device_profile_t prof = rdna4_v4_device_profile();
        gm_pretranslate_key_t pkey;
        if (gm_pretranslate_build_key(air, fn.name ?: @"", &prof, rtOpts, &pkey)) {
            int preRc = 0;
            char preErr[GM_PREXLATE_ERR_MAX] = { 0 };
            const gm_pretranslate_fg_rc_t fgrc = gm_pretranslate_foreground(
                &RDNA4R.pretranslate, &pkey, NULL, 0u, &preRc, preErr, sizeof(preErr));
            if ((fgrc == GM_PREXLATE_FG_HIT || fgrc == GM_PREXLATE_FG_STOLEN ||
                 fgrc == GM_PREXLATE_FG_JOINED) && preRc == 0) {
                if (!spvOut && !metaDataOut && !metaOut &&
                    gm_xlate_memcache_contains(&RDNA4R.xlateCtx.memcache, sha.UTF8String)) {
                    return YES;
                }
                NSData *preCached = rdna4_spv_lookup_raw(sha, NULL, 0u, NULL, NULL, metaDataOut, metaOut);
                if (preCached) {
                    if (spvOut) *spvOut = preCached;
                    return YES;
                }
            }
        }
    }
    return rdna4x_v4_translate_worker(air, fn.name ?: @"", sha, lctx,
                                      rtOpts, wantMatmul, spvOut, metaDataOut, metaOut, err);
}

static BOOL rdna4x_v4_translate_stage_coalesced(id<MTLFunction> fn, RDNA4LinkCtx *lctx,
                                                uint64_t deadlineNs,
                                                NSData **spvOut, NSData **metaDataOut,
                                                NSDictionary **metaOut, NSError **err) {
    if (lctx && lctx->linkageError) {
        if (err) *err = lctx->linkageError;
        return NO;
    }
    NSString *sha = (lctx && lctx->lsha.length == 64u) ? lctx->lsha : rdna4_fn_sha(fn);
    if (sha.length != 64u) {
        return gm_v4_translate_stage_cached(fn, lctx, spvOut, metaDataOut, metaOut, err);
    }
    char leaderErr[GARNET_XLATE_ERR_MAX] = { 0 };
    uint32_t slot = UINT32_MAX;
    const BOOL bounded = (deadlineNs != 0ull && deadlineNs != UINT64_MAX);
    int st = bounded
        ? garnet_xlate_inflight_begin_timed(&RDNA4R.xlateCtx.inflight, 'S', sha.UTF8String,
                                            deadlineNs, leaderErr, sizeof(leaderErr), &slot)
        : garnet_xlate_inflight_begin(&RDNA4R.xlateCtx.inflight, 'S', sha.UTF8String,
                                      leaderErr, sizeof(leaderErr), &slot);
    if (st == GARNET_XLATE_FOLLOWER_OK) {
        if (!spvOut && !metaDataOut && !metaOut &&
        gm_xlate_memcache_contains(&RDNA4R.xlateCtx.memcache, sha.UTF8String)) {
        return YES;
    }
    NSData *cached = rdna4_spv_lookup_raw(sha, NULL, 0u, NULL, NULL, metaDataOut, metaOut);
        if (cached) {
            if (spvOut) *spvOut = cached;
            return YES;
        }
    } else if (st == GARNET_XLATE_FOLLOWER_FAIL || st == GARNET_XLATE_FOLLOWER_TIMEOUT) {
        rdna4x_translation_error(err, [NSString stringWithUTF8String:leaderErr[0]
            ? leaderErr
            : (st == GARNET_XLATE_FOLLOWER_TIMEOUT ? "coalesced translation timed out" : "coalesced translation failed")]);
        return NO;
    }
    if (bounded && rdna4_now() >= deadlineNs) {
        if (st == GARNET_XLATE_LEADER) {
            garnet_xlate_inflight_finish(&RDNA4R.xlateCtx.inflight, slot, 0, "shader translation deadline exceeded");
        }
        rdna4x_translation_error(err, @"shader translation deadline exceeded");
        return NO;
    }
    NSError *localErr = nil;
    BOOL ok = gm_v4_translate_stage_cached(fn, lctx, spvOut, metaDataOut, metaOut, &localErr);
    if (st == GARNET_XLATE_LEADER) {
        const char *em = (!ok && localErr.localizedDescription.length) ? localErr.localizedDescription.UTF8String : NULL;
        garnet_xlate_inflight_finish(&RDNA4R.xlateCtx.inflight, slot, ok ? 1 : 0, em);
    }
    if (!ok && err) *err = localErr;
    return ok;
}

GARNET_INTERNAL BOOL rdna4x_translate_fn_with_samples_out(id<MTLFunction> fn, const char *stageKind,
                                                          uint64_t deadlineNs, NSData **spvOut,
                                                          NSDictionary **metaOut, NSError **err) {
    (void)stageKind;
    return rdna4x_v4_translate_stage_coalesced(fn, rdna4_lk_for(fn), deadlineNs, spvOut, NULL, metaOut, err);
}

GARNET_INTERNAL BOOL rdna4x_translate_fn_with_error(id<MTLFunction> fn, const char *role,
                                                    uint64_t deadlineNs, NSError **err) {
    (void)role;
    return rdna4x_v4_translate_stage_coalesced(fn, rdna4_lk_for(fn), deadlineNs, NULL, NULL, NULL, err);
}

static BOOL gm_v4_translate_compute_with_extra_opt(id fn, RDNA4LinkCtx *lctx,
                                                  uint32_t extraOptFlag, const char *linkedSalt,
                                                  NSData **spvOut, NSData **metaDataOut,
                                                  NSDictionary **metaOut, NSError **err) {
    if (!fn) {
        rdna4x_translation_error(err, @"compute variant translation missing function");
        return NO;
    }
    if (lctx && lctx->linkageError) {
        if (err) *err = lctx->linkageError;
        return NO;
    }
    NSData *air = rdna4_fn_bitcode_data(fn);
    if (!air.length) {
        rdna4x_translation_error(err, @"compute function missing AIR bitcode");
        return NO;
    }
    NSString *sha = rdna4_fn_sha_with_opts(fn, extraOptFlag);
    if (lctx && lctx->lsha.length == 64u) {
        char hex[65];
        gm_sha256_ctx_t ctx;
        gm_sha256_init(&ctx);
        gm_sha256_update(&ctx, lctx->lsha.UTF8String, 64u);
        gm_sha256_update(&ctx, linkedSalt, strlen(linkedSalt));
        uint8_t dig[32];
        gm_sha256_final(&ctx, dig);
        gm_hex_encode(dig, 32u, hex);
        sha = [NSString stringWithUTF8String:hex];
    }
    if (sha.length != 64u) {
        rdna4x_translation_error(err, @"failed to compute compute variant cache key");
        return NO;
    }
    NSData *cached = rdna4_spv_lookup_raw(sha, NULL, 0u, NULL, NULL, metaDataOut, metaOut);
    if (cached) {
        if (spvOut) *spvOut = cached;
        return YES;
    }
    uint32_t rtOpts = gm_v4_stage_opt_flags(fn, lctx, air, NULL) | extraOptFlag;
    NSString *fnName = [fn respondsToSelector:@selector(name)] ? [(id<MTLFunction>)fn name] : nil;
    return rdna4x_v4_translate_worker(air, fnName ?: @"", sha, lctx,
                                      rtOpts, NO, spvOut, metaDataOut, metaOut, err);
}

GARNET_INTERNAL BOOL rdna4x_v4_translate_compute_wide(id fn, RDNA4LinkCtx *lctx,
                                                      NSData **spvOut, NSData **metaDataOut,
                                                      NSError **err) {
    return gm_v4_translate_compute_with_extra_opt(
        fn, lctx, RDNA4X_V4_OPT_WIDE_BUFFERS, ":icb-wide-v4",
        spvOut, metaDataOut, NULL, err);
}

GARNET_INTERNAL BOOL rdna4x_v4_translate_compute_partial(id fn, RDNA4LinkCtx *lctx,
                                                         NSData **spvOut, NSData **metaDataOut,
                                                         NSDictionary **metaOut, NSError **err) {
    return gm_v4_translate_compute_with_extra_opt(
        fn, lctx, RDNA4X_V4_OPT_PARTIAL_THREADGROUPS, ":ptg-v4",
        spvOut, metaDataOut, metaOut, err);
}

/* ---- Unified Render-Pair Translation (VS + FS Interface Linking via ABI v4) ---- */
typedef struct {
    const rdna4x_v4_xlib *xl;
    const uint8_t *vAir; size_t vAirLen;
    const char *vName;
    const rdna4x_v4_linked_t *vLinked; size_t nVLinked;
    const uint8_t *fAir; size_t fAirLen;
    const char *fName;
    const rdna4x_v4_linked_t *fLinked; size_t nFLinked;
    rdna4x_v4_device_profile_t prof;
    rdna4x_v4_compile_options_t copts;
    uint8_t *vSpv; size_t vSpvLen;
    uint8_t *fSpv; size_t fSpvLen;
    uint8_t *meta; size_t metaLen;
    char ebuf[256];
    int rc;
} GMXlateRenderPairJob;

static void *gm_xlate_render_pair_job_fn(void *arg) {
    GMXlateRenderPairJob *j = (GMXlateRenderPairJob *)arg;
    const uint8_t *vn = j->vName ? (const uint8_t *)j->vName : NULL;
    const size_t vnLen = j->vName ? strlen(j->vName) : 0u;
    const uint8_t *fn = j->fName ? (const uint8_t *)j->fName : NULL;
    const size_t fnLen = j->fName ? strlen(j->fName) : 0u;

    /* Reuse single-parsed opaque AIR modules across VS/FS and shared metallibs. */
    if (RDNA4R.xlateCtx.modpool.initialized && j->xl &&
        j->xl->module_create && j->xl->module_destroy && j->xl->translate_render_modules &&
        j->vAir && j->vAirLen) {
        gm_xlate_mod_lease_t vLease = { 0 }, fLease = { 0 };
        BOOL modsOk = (gm_v4_acquire_air_module(j->xl, j->vAir, j->vAirLen, &vLease,
                                                j->ebuf, sizeof(j->ebuf)) == 0);
        if (modsOk && j->fAir && j->fAirLen) {
            modsOk = (gm_v4_acquire_air_module(j->xl, j->fAir, j->fAirLen, &fLease,
                                               j->ebuf, sizeof(j->ebuf)) == 0);
        }
        gm_xlate_mod_lease_t *vDepLeases = NULL, *fDepLeases = NULL;
        rdna4x_v4_linked_handle_t *vDepHandles = NULL, *fDepHandles = NULL;
        if (modsOk && j->nVLinked > 0u) {
            vDepLeases = (gm_xlate_mod_lease_t *)calloc(j->nVLinked, sizeof(*vDepLeases));
            vDepHandles = (rdna4x_v4_linked_handle_t *)calloc(j->nVLinked, sizeof(*vDepHandles));
            if (!vDepLeases || !vDepHandles) {
                modsOk = NO;
            } else {
                for (size_t i = 0u; i < j->nVLinked; ++i) {
                    if (gm_v4_acquire_air_module(j->xl, j->vLinked[i].air, j->vLinked[i].air_len,
                                                 &vDepLeases[i], j->ebuf, sizeof(j->ebuf)) != 0) {
                        modsOk = NO;
                        break;
                    }
                    vDepHandles[i].symbol = j->vLinked[i].symbol;
                    vDepHandles[i].symbol_len = j->vLinked[i].symbol_len;
                    vDepHandles[i].module = (const rdna4x_v4_module_t *)vDepLeases[i].handle;
                }
            }
        }
        if (modsOk && j->nFLinked > 0u) {
            fDepLeases = (gm_xlate_mod_lease_t *)calloc(j->nFLinked, sizeof(*fDepLeases));
            fDepHandles = (rdna4x_v4_linked_handle_t *)calloc(j->nFLinked, sizeof(*fDepHandles));
            if (!fDepLeases || !fDepHandles) {
                modsOk = NO;
            } else {
                for (size_t i = 0u; i < j->nFLinked; ++i) {
                    if (gm_v4_acquire_air_module(j->xl, j->fLinked[i].air, j->fLinked[i].air_len,
                                                 &fDepLeases[i], j->ebuf, sizeof(j->ebuf)) != 0) {
                        modsOk = NO;
                        break;
                    }
                    fDepHandles[i].symbol = j->fLinked[i].symbol;
                    fDepHandles[i].symbol_len = j->fLinked[i].symbol_len;
                    fDepHandles[i].module = (const rdna4x_v4_module_t *)fDepLeases[i].handle;
                }
            }
        }
        if (modsOk) {
            j->rc = j->xl->translate_render_modules(
                (const rdna4x_v4_module_t *)vLease.handle, vn, vnLen, vDepHandles, j->nVLinked,
                (const rdna4x_v4_module_t *)fLease.handle, fn, fnLen, fDepHandles, j->nFLinked,
                &j->prof, &j->copts,
                &j->vSpv, &j->vSpvLen,
                j->fAir ? &j->fSpv : NULL, j->fAir ? &j->fSpvLen : NULL,
                &j->meta, &j->metaLen,
                j->ebuf, sizeof(j->ebuf));
        }
        if (vDepLeases) {
            for (size_t i = 0u; i < j->nVLinked; ++i) gm_xlate_modpool_release(&RDNA4R.xlateCtx.modpool, &vDepLeases[i]);
        }
        if (fDepLeases) {
            for (size_t i = 0u; i < j->nFLinked; ++i) gm_xlate_modpool_release(&RDNA4R.xlateCtx.modpool, &fDepLeases[i]);
        }
        free(vDepLeases); free(vDepHandles);
        free(fDepLeases); free(fDepHandles);
        gm_xlate_modpool_release(&RDNA4R.xlateCtx.modpool, &fLease);
        gm_xlate_modpool_release(&RDNA4R.xlateCtx.modpool, &vLease);
        if (modsOk) return NULL;
    }

    if ((j->nVLinked > 0u || j->nFLinked > 0u) && j->xl->translate_render_linked) {
        j->rc = j->xl->translate_render_linked(
            j->vAir, j->vAirLen, vn, vnLen, j->vLinked, j->nVLinked,
            j->fAir, j->fAirLen, fn, fnLen, j->fLinked, j->nFLinked,
            &j->prof, &j->copts,
            &j->vSpv, &j->vSpvLen,
            j->fAir ? &j->fSpv : NULL, j->fAir ? &j->fSpvLen : NULL,
            &j->meta, &j->metaLen,
            j->ebuf, sizeof(j->ebuf));
    } else if (j->xl->translate_render) {
        j->rc = j->xl->translate_render(
            j->vAir, j->vAirLen, vn, vnLen,
            j->fAir, j->fAirLen, fn, fnLen,
            &j->prof, &j->copts,
            &j->vSpv, &j->vSpvLen,
            j->fAir ? &j->fSpv : NULL, j->fAir ? &j->fSpvLen : NULL,
            &j->meta, &j->metaLen,
            j->ebuf, sizeof(j->ebuf));
    } else {
        snprintf(j->ebuf, sizeof(j->ebuf), "gm2vrt_shader_translate_render unavailable");
        j->rc = -1;
    }
    return NULL;
}

static void gm_render_pair_cache_keys(const char pairSha[65],
                                      NSString **vKeyOut, NSString **fKeyOut) {
    /* Derive distinct valid 64-hex keys for vertex and fragment SPIR-V slots
     * in the shared memcache/disk cache so both stages cache cleanly. */
    char vHex[65], fHex[65];
    char tmp[80];
    int n1 = snprintf(tmp, sizeof(tmp), "v:%s", pairSha);
    gm_sha256_hex(tmp, n1 > 0 ? (size_t)n1 : 0u, vHex);
    int n2 = snprintf(tmp, sizeof(tmp), "f:%s", pairSha);
    gm_sha256_hex(tmp, n2 > 0 ? (size_t)n2 : 0u, fHex);
    if (vKeyOut) *vKeyOut = [NSString stringWithUTF8String:vHex];
    if (fKeyOut) *fKeyOut = [NSString stringWithUTF8String:fHex];
}

static void gm_audit_render_descriptor_gl_spi(id descriptor) {
    if (!descriptor) return;
    if (rdna4x_bool_prop(descriptor, "alphaTestEnabled")) {
        RDNA4_ONCE("render descriptor requests private alphaTestEnabled SPI; proceeding without fatal refusal");
    }
    if (rdna4x_bool_prop(descriptor, "pointSmoothEnabled")) {
        RDNA4_ONCE("render descriptor requests private pointSmoothEnabled SPI; proceeding without fatal refusal");
    }
}

/* ---- ABI v5 Full-Descriptor Translation Bridge (Render, Tile, Mesh, Compute Variants) ---- */

static NSUInteger gm_v5_uint_prop(id obj, const char *selName, NSUInteger fallback) {
    if (!obj || !selName) return fallback;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return fallback;
    return ((NSUInteger (*)(id, SEL))objc_msgSend)(obj, s);
}

static float gm_v5_float_prop(id obj, const char *selName, float fallback) {
    if (!obj || !selName) return fallback;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return fallback;
    return ((float (*)(id, SEL))objc_msgSend)(obj, s);
}

typedef struct {
    rdna4x_v5_stage_spec_t spec;
    gm_xlate_mod_lease_t mainLease;
    BOOL hasMainLease;
    gm_xlate_mod_lease_t *depLeases;
    rdna4x_v4_linked_handle_t *depHandles;
    rdna4x_v4_linked_t *rawLinked;
    size_t nlinked;
} GMV5StageLease;

static void gm_v5_stage_lease_release(GMV5StageLease *l) {
    if (!l) return;
    if (l->depLeases) {
        for (size_t i = 0u; i < l->nlinked; ++i) {
            gm_xlate_modpool_release(&RDNA4R.xlateCtx.modpool, &l->depLeases[i]);
        }
    }
    if (l->hasMainLease) {
        gm_xlate_modpool_release(&RDNA4R.xlateCtx.modpool, &l->mainLease);
    }
    free(l->depLeases);
    free(l->depHandles);
    free(l->rawLinked);
    memset(l, 0, sizeof(*l));
}

static BOOL gm_v5_stage_lease_prepare(const rdna4x_v4_xlib *xl, id<MTLFunction> fn,
                                      NSData *air, RDNA4LinkCtx *lctx,
                                      GMV5StageLease *out, NSError **err) {
    memset(out, 0, sizeof(*out));
    if (!air.length) return YES;
    NSString *nm = ([fn respondsToSelector:@selector(name)] ? fn.name : nil) ?: @"";
    const char *nmUtf8 = nm.UTF8String;
    out->spec.entry_name = nmUtf8 ? (const uint8_t *)nmUtf8 : NULL;
    out->spec.entry_name_len = nmUtf8 ? strlen(nmUtf8) : 0u;
    out->spec.air = (const uint8_t *)air.bytes;
    out->spec.air_len = air.length;

    if (!gm_pack_linked_array(lctx, &out->rawLinked, &out->nlinked, err)) {
        return NO;
    }
    if (xl && xl->module_create && xl->module_destroy) {
        char ebuf[128] = { 0 };
        if (gm_v4_acquire_air_module(xl, (const uint8_t *)air.bytes, air.length,
                                     &out->mainLease, ebuf, sizeof(ebuf)) == 0 &&
            out->mainLease.handle) {
            out->hasMainLease = YES;
            out->spec.module = (const rdna4x_v4_module_t *)out->mainLease.handle;
            if (out->nlinked > 0u) {
                out->depLeases = (gm_xlate_mod_lease_t *)calloc(out->nlinked, sizeof(*out->depLeases));
                out->depHandles = (rdna4x_v4_linked_handle_t *)calloc(out->nlinked, sizeof(*out->depHandles));
                if (out->depLeases && out->depHandles) {
                    BOOL depsOk = YES;
                    for (size_t i = 0u; i < out->nlinked; ++i) {
                        if (gm_v4_acquire_air_module(xl, out->rawLinked[i].air, out->rawLinked[i].air_len,
                                                     &out->depLeases[i], ebuf, sizeof(ebuf)) != 0 ||
                            !out->depLeases[i].handle) {
                            depsOk = NO;
                            break;
                        }
                        out->depHandles[i].symbol = out->rawLinked[i].symbol;
                        out->depHandles[i].symbol_len = out->rawLinked[i].symbol_len;
                        out->depHandles[i].module = (const rdna4x_v4_module_t *)out->depLeases[i].handle;
                    }
                    if (depsOk) {
                        out->spec.linked = out->depHandles;
                        out->spec.nlinked = out->nlinked;
                    }
                }
            }
        }
    }
    return YES;
}

static void gm_v5_fill_color_attachments(id desc, rdna4x_v5_color_attachment_t out[8],
                                         uint32_t colorFmtsOut[8], uint32_t *maxColorsOut) {
    for (uint32_t i = 0u; i < 8u; ++i) {
        rdna4x_v5_color_attachment_init(&out[i], 0u);
        if (colorFmtsOut) colorFmtsOut[i] = 0u;
    }
    uint32_t maxColors = 0u;
    id cas = rdna4x_prop(desc, "colorAttachments");
    if (cas) {
        for (uint32_t i = 0u; i < 8u; ++i) {
            MTLRenderPipelineColorAttachmentDescriptor *ca =
                [cas respondsToSelector:@selector(objectAtIndexedSubscript:)] ? cas[i] : nil;
            if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
            /* Preserve the fragment alpha for the A8 attachment export. */
            const uint32_t effFmt = (ca.pixelFormat == MTLPixelFormatA8Unorm)
                ? (uint32_t)MTLPixelFormatRGBA8Unorm
                : (uint32_t)ca.pixelFormat;
            rdna4x_v5_color_attachment_init(&out[i], effFmt);
            out[i].blending_enabled = ca.isBlendingEnabled ? 1u : 0u;
            out[i].src_rgb          = (uint32_t)ca.sourceRGBBlendFactor;
            out[i].dst_rgb          = (uint32_t)ca.destinationRGBBlendFactor;
            out[i].rgb_op           = (uint32_t)ca.rgbBlendOperation;
            out[i].src_alpha        = (uint32_t)ca.sourceAlphaBlendFactor;
            out[i].dst_alpha        = (uint32_t)ca.destinationAlphaBlendFactor;
            out[i].alpha_op         = (uint32_t)ca.alphaBlendOperation;
            out[i].write_mask       = (uint32_t)ca.writeMask;
            if (colorFmtsOut) colorFmtsOut[i] = effFmt;
            maxColors = i + 1u;
        }
    }
    if (maxColorsOut) *maxColorsOut = maxColors;
}

static void gm_v5_fill_tessellation_desc(id desc, rdna4x_v5_tessellation_desc_t *out, BOOL *hasTessOut) {
    memset(out, 0, sizeof(*out));
    const NSUInteger maxFact = gm_v5_uint_prop(desc, "maxTessellationFactor", 16u);
    const NSUInteger part    = gm_v5_uint_prop(desc, "tessellationPartitionMode", 0u);
    const NSUInteger wind    = gm_v5_uint_prop(desc, "tessellationOutputWindingOrder", 0u);
    const NSUInteger idxTy   = gm_v5_uint_prop(desc, "tessellationControlPointIndexType", 0u);
    const NSUInteger stepFn  = gm_v5_uint_prop(desc, "tessellationFactorStepFunction", 0u);
    const BOOL scaleEn       = rdna4x_bool_prop(desc, "isTessellationFactorScaleEnabled");
    const NSUInteger factFmt = gm_v5_uint_prop(desc, "tessellationFactorFormat", 0u);
    out->partition_mode             = (uint32_t)part;
    out->output_winding_order       = (uint32_t)wind;
    out->control_point_index_type   = (uint32_t)idxTy;
    out->step_function              = (uint32_t)stepFn;
    out->max_tessellation_factor    = (uint32_t)(maxFact ? maxFact : 16u);
    out->factor_scale_enabled       = scaleEn ? 1u : 0u;
    out->tessellation_factor_format = (uint32_t)factFmt;
    const BOOL nonDefault = (part != 0u || wind != 0u || idxTy != 0u || stepFn != 0u ||
                             (maxFact != 0u && maxFact != 16u) || scaleEn || factFmt != 0u);
    if (hasTessOut) *hasTessOut = nonDefault;
}

static void gm_v5_fill_private_render_state(id desc, rdna4x_v5_private_render_state_t *out,
                                            BOOL *hasNonDefaultOut) {
    rdna4x_v5_private_render_state_init(out);
    out->sample_mask                     = (uint64_t)gm_v5_uint_prop(desc, "sampleMask", UINT64_MAX);
    float cov = gm_v5_float_prop(desc, "sampleCoverage", 1.0f);
    if (isnan(cov)) cov = 0.0f;
    memcpy(&out->sample_coverage_bits, &cov, sizeof(out->sample_coverage_bits));
    out->sample_coverage_invert          = rdna4x_bool_prop(desc, "sampleCoverageInvert") ? 1u : 0u;
    out->alpha_test_enabled              = rdna4x_bool_prop(desc, "alphaTestEnabled") ? 1u : 0u;
    out->alpha_test_function             = (uint64_t)gm_v5_uint_prop(desc, "alphaTestFunction", 0u);
    out->logic_operation_enabled         = rdna4x_bool_prop(desc, "isLogicOperationEnabled") ? 1u : 0u;
    out->logic_operation                 = (uint64_t)gm_v5_uint_prop(desc, "logicOperation", 0u);
    out->clip_distance_enable_mask       = (uint32_t)gm_v5_uint_prop(desc, "clipDistanceEnableMask", 0xFFu);
    out->point_smooth_enabled            = rdna4x_bool_prop(desc, "pointSmoothEnabled") ? 1u : 0u;
    out->point_coord_lower_left          = rdna4x_bool_prop(desc, "isPointCoordLowerLeft") ? 1u : 0u;
    out->point_size_output_vs            = rdna4x_bool_prop(desc, "isPointSizeOutputVS") ? 1u : 0u;
    out->two_side_enabled                = rdna4x_bool_prop(desc, "isTwoSideEnabled") ? 1u : 0u;
    out->vertex_depth_compare_clamp_mask = (uint32_t)gm_v5_uint_prop(desc, "vertexDepthCompareClampMask", 0u);
    out->fragment_depth_compare_clamp_mask = (uint32_t)gm_v5_uint_prop(desc, "fragmentDepthCompareClampMask", 0u);
    out->depth_stencil_write_disabled    = rdna4x_bool_prop(desc, "isDepthStencilWriteDisabled") ? 1u : 0u;
    out->needs_custom_border_color_samplers = rdna4x_bool_prop(desc, "needsCustomBorderColorSamplers") ? 1u : 0u;
    out->vertex_amplification_mode       = (uint64_t)gm_v5_uint_prop(desc, "vertexAmplificationMode", 0u);
    out->explicit_visibility_group_id    = (uint32_t)gm_v5_uint_prop(desc, "explicitVisibilityGroupID", RDNA4X_V5_NO_EXPLICIT_VIS_GROUP);
    out->open_gl_mode_enabled            = rdna4x_bool_prop(desc, "openGLModeEnabled") ? 1u : 0u;

    const BOOL nonDef =
        out->sample_mask != UINT64_MAX ||
        out->sample_coverage_bits != 0x3F800000u ||
        out->sample_coverage_invert ||
        out->alpha_test_enabled ||
        out->logic_operation_enabled ||
        out->clip_distance_enable_mask != 0xFFu ||
        out->point_smooth_enabled ||
        out->point_coord_lower_left ||
        out->point_size_output_vs ||
        out->two_side_enabled ||
        out->vertex_depth_compare_clamp_mask ||
        out->fragment_depth_compare_clamp_mask ||
        out->depth_stencil_write_disabled ||
        out->needs_custom_border_color_samplers ||
        out->vertex_amplification_mode ||
        out->explicit_visibility_group_id != RDNA4X_V5_NO_EXPLICIT_VIS_GROUP ||
        out->open_gl_mode_enabled;
    if (hasNonDefaultOut) *hasNonDefaultOut = nonDef;
}

typedef struct {
    const rdna4x_v5_xlib *xl5;
    const rdna4x_v5_device_profile_t *prof;
    const void *desc;
    const uint8_t *variantJson;
    size_t variantJsonLen;
    uint8_t *outSpv[3];
    size_t outSpvLen[3];
    uint8_t *outMeta;
    size_t outMetaLen;
    char ebuf[256];
    int kind; /* 0=render, 1=tile, 2=mesh, 3=compute */
    int rc;
} GMXlateV5Job;

static void *gm_xlate_v5_job_fn(void *arg) {
    GMXlateV5Job *j = (GMXlateV5Job *)arg;
    if (!j || !j->xl5) return NULL;
    if (j->kind == 0) {
        j->rc = j->xl5->compile_render(
            (const rdna4x_v5_render_desc_t *)j->desc, j->prof,
            j->variantJson, j->variantJsonLen,
            &j->outSpv[0], &j->outSpvLen[0],
            &j->outSpv[1], &j->outSpvLen[1],
            &j->outMeta, &j->outMetaLen, j->ebuf, sizeof(j->ebuf));
    } else if (j->kind == 1) {
        j->rc = j->xl5->compile_tile(
            (const rdna4x_v5_tile_desc_t *)j->desc, j->prof,
            j->variantJson, j->variantJsonLen,
            &j->outSpv[0], &j->outSpvLen[0],
            &j->outMeta, &j->outMetaLen, j->ebuf, sizeof(j->ebuf));
    } else if (j->kind == 2) {
        j->rc = j->xl5->compile_mesh(
            (const rdna4x_v5_mesh_desc_t *)j->desc, j->prof,
            j->variantJson, j->variantJsonLen,
            &j->outSpv[0], &j->outSpvLen[0],
            &j->outSpv[1], &j->outSpvLen[1],
            &j->outSpv[2], &j->outSpvLen[2],
            &j->outMeta, &j->outMetaLen, j->ebuf, sizeof(j->ebuf));
    } else if (j->kind == 3) {
        j->rc = j->xl5->compile_compute(
            (const rdna4x_v5_compute_desc_t *)j->desc, j->prof,
            j->variantJson, j->variantJsonLen,
            &j->outSpv[0], &j->outSpvLen[0],
            &j->outMeta, &j->outMetaLen, j->ebuf, sizeof(j->ebuf));
    } else {
        j->rc = -1;
    }
    return NULL;
}

static void gm_xlate_v5_free_outputs(const rdna4x_v4_xlib *xl, GMXlateV5Job *j) {
    if (!j || !xl || !xl->freep) return;
    for (int i = 0; i < 3; ++i) {
        if (j->outSpv[i]) xl->freep(j->outSpv[i], j->outSpvLen[i]);
        j->outSpv[i] = NULL;
        j->outSpvLen[i] = 0u;
    }
    if (j->outMeta) xl->freep(j->outMeta, j->outMetaLen);
    j->outMeta = NULL;
    j->outMetaLen = 0u;
}

GARNET_INTERNAL BOOL rdna4x_v5_translate_render_pair_variant(id descriptor, NSData *variantJson,
                                                                    NSData **vsSpv, NSData **fsSpv,
                                                                    NSData **vsMetaData, NSData **fsMetaData,
                                                                    NSError **err) {
    if (vsSpv) *vsSpv = nil;
    if (fsSpv) *fsSpv = nil;
    if (vsMetaData) *vsMetaData = nil;
    if (fsMetaData) *fsMetaData = nil;
    if (!descriptor) return NO;

    gm_audit_render_descriptor_gl_spi(descriptor);
    const BOOL rasterEnabled = [descriptor respondsToSelector:@selector(isRasterizationEnabled)]
        ? rdna4x_bool_prop(descriptor, "isRasterizationEnabled")
        : YES;

    id<MTLFunction> vs = rdna4x_prop(descriptor, "vertexFunction");
    id<MTLFunction> fs = rasterEnabled ? rdna4x_prop(descriptor, "fragmentFunction") : nil;
    if (!vs) {
        if (err) *err = rdna4_err(41, @"render pipeline descriptor missing vertexFunction");
        return NO;
    }
    RDNA4LinkCtx *vlk = rdna4_lk_for(vs);
    RDNA4LinkCtx *flk = fs ? rdna4_lk_for(fs) : nil;
    if (vlk && vlk->linkageError) { if (err) *err = vlk->linkageError; return NO; }
    if (flk && flk->linkageError) { if (err) *err = flk->linkageError; return NO; }

    NSData *vAir = rdna4_fn_bitcode_data(vs);
    NSData *fAir = fs ? rdna4_fn_bitcode_data(fs) : nil;
    if (!vAir.length) {
        if (err) *err = rdna4_err(41, @"vertex function missing AIR bitcode");
        return NO;
    }
    if (fs && !fAir.length) {
        if (err) *err = rdna4_err(41, @"fragment function missing AIR bitcode");
        return NO;
    }

    MTLRenderPipelineDescriptor *rpd = (MTLRenderPipelineDescriptor *)descriptor;
    rdna4x_v5_color_attachment_t colorAtts[8];
    uint32_t colorFmts[8] = { 0 };
    uint32_t maxColors = 0u;
    gm_v5_fill_color_attachments(rpd, colorAtts, colorFmts, &maxColors);
    uint32_t depthFmt = [rpd respondsToSelector:@selector(depthAttachmentPixelFormat)]
        ? (uint32_t)rpd.depthAttachmentPixelFormat : 0u;
    uint32_t stencilFmt = [rpd respondsToSelector:@selector(stencilAttachmentPixelFormat)]
        ? (uint32_t)rpd.stencilAttachmentPixelFormat : 0u;
    uint32_t samples = [rpd respondsToSelector:@selector(rasterSampleCount)] && rpd.rasterSampleCount
        ? (uint32_t)rpd.rasterSampleCount : 1u;

    rdna4x_v4_vertex_buffer_layout_t vlayouts[RDNA4X_V4_MAX_VERTEX_LAYOUTS];
    rdna4x_v4_vertex_attribute_t vattrs[RDNA4X_V4_MAX_VERTEX_ATTRIBUTES];
    rdna4x_v4_vertex_descriptor_t vdesc;
    memset(&vdesc, 0, sizeof(vdesc));
    vdesc.struct_size = (uint32_t)sizeof(vdesc);
    MTLVertexDescriptor *mvd = [rpd respondsToSelector:@selector(vertexDescriptor)] ? rpd.vertexDescriptor : nil;
    if (mvd) {
        uint32_t usedBufMask = 0u;
        for (uint32_t i = 0u; i < RDNA4X_V4_MAX_VERTEX_ATTRIBUTES; ++i) {
            MTLVertexAttributeDescriptor *ad = mvd.attributes[i];
            if (!ad || ad.format == MTLVertexFormatInvalid) continue;
            if (ad.bufferIndex < RDNA4X_V4_MAX_VERTEX_LAYOUTS) {
                usedBufMask |= (1u << (uint32_t)ad.bufferIndex);
            }
            vattrs[vdesc.attribute_count++] = (rdna4x_v4_vertex_attribute_t){
                .attribute_index = i,
                .format = (uint32_t)ad.format,
                .offset = (uint32_t)ad.offset,
                .buffer_index = (uint32_t)ad.bufferIndex,
            };
        }
        BOOL vsDefinitelyHasNoStageIn = NO;
        if (vdesc.attribute_count == 0u && vs) {
            id vaObj = rdna4x_prop(vs, "vertexAttributes");
            if ([vaObj isKindOfClass:[NSArray class]] && [(NSArray *)vaObj count] == 0u) {
                vsDefinitelyHasNoStageIn = YES;
            }
        }
        for (uint32_t i = 0u; i < RDNA4X_V4_MAX_VERTEX_LAYOUTS; ++i) {
            MTLVertexBufferLayoutDescriptor *ld = mvd.layouts[i];
            if (!ld) continue;
            BOOL needed = ((usedBufMask >> i) & 1u) != 0u;
            if (!needed && ld.stride == 0u && ld.stepFunction == MTLVertexStepFunctionPerVertex && ld.stepRate == 1u) {
                continue;
            }
            if (vsDefinitelyHasNoStageIn) {
                const BOOL validStep =
                    (ld.stepFunction == MTLVertexStepFunctionConstant && ld.stepRate == 0u) ||
                    (ld.stepFunction == MTLVertexStepFunctionPerVertex && ld.stepRate == 1u) ||
                    ((ld.stepFunction == MTLVertexStepFunctionPerInstance ||
                      ld.stepFunction == MTLVertexStepFunctionPerPatch ||
                      ld.stepFunction == MTLVertexStepFunctionPerPatchControlPoint) &&
                     ld.stepRate >= 1u);
                if (validStep) continue;
            }
            uint32_t stride = (ld.stride == MTLBufferLayoutStrideDynamic)
                ? RDNA4X_V4_STRIDE_DYNAMIC : (uint32_t)ld.stride;
            vlayouts[vdesc.layout_count++] = (rdna4x_v4_vertex_buffer_layout_t){
                .buffer_index = i,
                .stride = stride,
                .step_function = (uint32_t)ld.stepFunction,
                .step_rate = (uint32_t)ld.stepRate,
            };
        }
        if (vdesc.layout_count) vdesc.layouts = vlayouts;
        if (vdesc.attribute_count) vdesc.attributes = vattrs;
    }

    uint32_t renderFlags = (uint32_t)(rdna4_v4_rt_option_flags(vs) | (fs ? rdna4_v4_rt_option_flags(fs) : 0ull));
    const char *wideEnv = garnet_getenv("GARNET_XLATE_V4_WIDE_BUFFERS");
    if (wideEnv && strcmp(wideEnv, "1") == 0) renderFlags |= RDNA4X_V4_OPT_WIDE_BUFFERS;
    renderFlags = rdna4x_v4_apply_fastpath_env(renderFlags, garnet_getenv("GARNET_NATIVE_FASTPATH"));
    renderFlags = rdna4x_v4_apply_rasterization_opt(renderFlags, rasterEnabled ? 1 : 0);

    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(err);
    if (!xl) return NO;
    const rdna4x_v5_xlib *xl5 = rdna4x_v5_ensure_xlib();
    const BOOL useV5 = (xl5 != NULL) ? YES : NO;

    rdna4x_v5_tessellation_desc_t tessDesc;
    BOOL hasTess = NO;
    gm_v5_fill_tessellation_desc(rpd, &tessDesc, &hasTess);

    rdna4x_v5_private_render_state_t privState;
    BOOL hasPriv = NO;
    gm_v5_fill_private_render_state(rpd, &privState, &hasPriv);

    const uint32_t alphaToCov = ([rpd respondsToSelector:@selector(isAlphaToCoverageEnabled)] && rpd.isAlphaToCoverageEnabled) ? 1u : 0u;
    const uint32_t alphaToOne = ([rpd respondsToSelector:@selector(isAlphaToOneEnabled)] && rpd.isAlphaToOneEnabled) ? 1u : 0u;
    const uint32_t inputTopo  = (uint32_t)gm_v5_uint_prop(rpd, "inputPrimitiveTopology", 0u);
    const uint32_t maxAmp     = (uint32_t)(gm_v5_uint_prop(rpd, "maxVertexAmplificationCount", 1u) ?: 1u);
    const uint32_t suppIcb    = rdna4x_bool_prop(rpd, "supportIndirectCommandBuffers") ? 1u : 0u;
    const uint32_t maxVCs     = (uint32_t)(gm_v5_uint_prop(rpd, "maxVertexCallStackDepth", 1u) ?: 1u);
    const uint32_t maxFCs     = (uint32_t)(gm_v5_uint_prop(rpd, "maxFragmentCallStackDepth", 1u) ?: 1u);
    const uint32_t rounding   = (uint32_t)gm_v5_uint_prop(rpd, "textureWriteRoundingMode", 0u);

    NSString *vSha = (vlk && vlk->lsha.length == 64u) ? vlk->lsha : rdna4_fn_sha(vs);
    NSString *fSha = fs ? ((flk && flk->lsha.length == 64u) ? flk->lsha : rdna4_fn_sha(fs)) : nil;
    char basePairSha[65] = { 0 };
    if (vSha.length != 64u || (fs && fSha.length != 64u) ||
        rdna4x_v4_render_cache_sha_v2(basePairSha, vSha.UTF8String, fSha ? fSha.UTF8String : NULL,
                                      colorFmts, maxColors, depthFmt, stencilFmt, samples,
                                      (vdesc.layout_count || vdesc.attribute_count) ? &vdesc : NULL) != 0) {
        if (err) *err = rdna4_err(41, @"failed to compute render pair cache key");
        return NO;
    }
    char pairSha[65] = { 0 };
    {
        gm_sha256_ctx_t pctx;
        gm_sha256_init(&pctx);
        gm_sha256_update(&pctx, basePairSha, 64u);
        gm_sha256_update(&pctx, &renderFlags, sizeof(renderFlags));
        if (useV5) {
            static const char kV5RenderTag[] = ":v5";
            gm_sha256_update(&pctx, kV5RenderTag, sizeof(kV5RenderTag) - 1u);
            gm_sha256_update(&pctx, colorAtts, sizeof(colorAtts));
            const uint32_t metaScalars[8] = {
                alphaToCov, alphaToOne, inputTopo, maxAmp, suppIcb, maxVCs, maxFCs, rounding
            };
            gm_sha256_update(&pctx, metaScalars, sizeof(metaScalars));
            if (hasTess) gm_sha256_update(&pctx, &tessDesc, sizeof(tessDesc));
            if (hasPriv) gm_sha256_update(&pctx, &privState, sizeof(privState));
            if (variantJson.length) {
                gm_sha256_update(&pctx, variantJson.bytes, variantJson.length);
            }
        }
        uint8_t pdig[32];
        gm_sha256_final(&pctx, pdig);
        gm_hex_encode(pdig, 32u, pairSha);
    }

    NSString *vCacheKey = nil, *fCacheKey = nil;
    gm_render_pair_cache_keys(pairSha, &vCacheKey, &fCacheKey);

    /* Fast path: cache hit for both VS (+ unified render meta) and optional FS. */
    NSData *hitMeta = nil, *hitFMeta = nil;
    NSData *hitV = rdna4_spv_lookup_raw(vCacheKey, NULL, 0u, NULL, NULL, &hitMeta, NULL);
    NSData *hitF = fs ? rdna4_spv_lookup_raw(fCacheKey, NULL, 0u, NULL, NULL, &hitFMeta, NULL) : nil;
    if (hitV.length && (!fs || hitF.length)) {
        if (vsSpv) *vsSpv = hitV;
        if (fsSpv) *fsSpv = hitF;
        if (vsMetaData) *vsMetaData = hitMeta;
        if (fsMetaData && fs) *fsMetaData = hitFMeta.length ? hitFMeta : hitMeta;
        return YES;
    }

    if (!useV5 && variantJson.length) {
        if (err) *err = rdna4_err(42, @"ABI v5 VariantKey requested on v4-only translator library");
        return NO;
    }

    /* Coalesce concurrent identical render-pair translations (bounded 2 s wait in WindowServer). */
    char leaderErr[GARNET_XLATE_ERR_MAX] = { 0 };
    uint32_t slot = UINT32_MAX;
    const uint64_t pairDeadline = rdna4_is_ws() ? (rdna4_now() + UINT64_C(2000000000)) : 0ull;
    int st = pairDeadline
        ? garnet_xlate_inflight_begin_timed(&RDNA4R.xlateCtx.inflight, 'R', pairSha,
                                            pairDeadline, leaderErr, sizeof(leaderErr), &slot)
        : garnet_xlate_inflight_begin(&RDNA4R.xlateCtx.inflight, 'R', pairSha,
                                      leaderErr, sizeof(leaderErr), &slot);
    if (st == GARNET_XLATE_FOLLOWER_OK) {
        hitMeta = nil;
        hitFMeta = nil;
        hitV = rdna4_spv_lookup_raw(vCacheKey, NULL, 0u, NULL, NULL, &hitMeta, NULL);
        hitF = fs ? rdna4_spv_lookup_raw(fCacheKey, NULL, 0u, NULL, NULL, &hitFMeta, NULL) : nil;
        if (hitV.length && (!fs || hitF.length)) {
            if (vsSpv) *vsSpv = hitV;
            if (fsSpv) *fsSpv = hitF;
            if (vsMetaData) *vsMetaData = hitMeta;
            if (fsMetaData && fs) *fsMetaData = hitFMeta.length ? hitFMeta : hitMeta;
            return YES;
        }
    } else if (st == GARNET_XLATE_FOLLOWER_FAIL || st == GARNET_XLATE_FOLLOWER_TIMEOUT) {
        rdna4x_translation_error(err, [NSString stringWithUTF8String:leaderErr[0]
            ? leaderErr
            : (st == GARNET_XLATE_FOLLOWER_TIMEOUT ? "coalesced render pair translation timed out" : "coalesced render pair translation failed")]);
        return NO;
    }

    if (useV5) {
        GMV5StageLease vLease, fLease;
        NSError *prepErr = nil;
        if (!gm_v5_stage_lease_prepare(xl, vs, vAir, vlk, &vLease, &prepErr) ||
            (fs && !gm_v5_stage_lease_prepare(xl, fs, fAir, flk, &fLease, &prepErr))) {
            gm_v5_stage_lease_release(&vLease);
            if (fs) gm_v5_stage_lease_release(&fLease);
            if (st == GARNET_XLATE_LEADER) {
                garnet_xlate_inflight_finish(&RDNA4R.xlateCtx.inflight, slot, 0,
                                             prepErr.localizedDescription.UTF8String);
            }
            if (err) *err = prepErr;
            return NO;
        }
        if (!fs) memset(&fLease, 0, sizeof(fLease));

        rdna4x_v5_device_profile_t prof5 = rdna4x_v5_device_profile();
        rdna4x_v5_render_desc_t r5;
        memset(&r5, 0, sizeof(r5));
        r5.struct_size                   = (uint32_t)sizeof(r5);
        r5.version                       = RDNA4X_V5_ABI_VERSION;
        r5.flags                         = renderFlags;
        r5.vertex                        = vLease.spec;
        if (fs) r5.fragment              = fLease.spec;
        memcpy(r5.color_attachments, colorAtts, sizeof(r5.color_attachments));
        r5.depth_format                  = depthFmt;
        r5.stencil_format                = stencilFmt;
        r5.raster_sample_count           = samples;
        r5.alpha_to_coverage             = alphaToCov;
        r5.alpha_to_one                  = alphaToOne;
        r5.rasterization_enabled         = rasterEnabled ? 1u : 0u;
        r5.input_primitive_topology      = inputTopo;
        r5.max_vertex_amplification_count = maxAmp;
        r5.support_icb                   = suppIcb;
        r5.max_vertex_call_stack_depth   = maxVCs;
        r5.max_fragment_call_stack_depth = maxFCs;
        r5.texture_write_rounding_mode   = rounding;
        if (vdesc.layout_count || vdesc.attribute_count) r5.vertex_descriptor = &vdesc;
        if (hasTess) r5.tessellation     = &tessDesc;
        if (hasPriv) r5.private_state    = &privState;

        GMXlateV5Job job;
        memset(&job, 0, sizeof(job));
        job.xl5 = xl5;
        job.prof = &prof5;
        job.desc = &r5;
        job.variantJson = variantJson.length ? (const uint8_t *)variantJson.bytes : NULL;
        job.variantJsonLen = variantJson.length;
        job.kind = 0;
        job.rc = -1;
        (void)rdna4x_run_on_worker_stack(gm_xlate_v5_job_fn, &job);

        gm_v5_stage_lease_release(&vLease);
        if (fs) gm_v5_stage_lease_release(&fLease);

        const BOOL ok = (job.rc == 0 && job.outSpv[0] != NULL && job.outSpvLen[0] >= 20u &&
                         (!fs || (job.outSpv[1] != NULL && job.outSpvLen[1] >= 20u)));
        if (ok) {
            NSString *cacheDir = rdna4x_v4_user_dir();
            (void)rdna4x_v4_store_cache_entry(cacheDir.UTF8String, &RDNA4R.xlateCtx.memcache,
                                              vCacheKey.UTF8String, job.outSpv[0], job.outSpvLen[0],
                                              job.outMeta, job.outMetaLen, "v5-rv", NULL, 0u);
            if (fs && job.outSpv[1] && job.outSpvLen[1]) {
                (void)rdna4x_v4_store_cache_entry(cacheDir.UTF8String, &RDNA4R.xlateCtx.memcache,
                                                  fCacheKey.UTF8String, job.outSpv[1], job.outSpvLen[1],
                                                  job.outMeta, job.outMetaLen, "v5-rf", NULL, 0u);
            }
            if (vsSpv) *vsSpv = [NSData dataWithBytes:job.outSpv[0] length:job.outSpvLen[0]];
            if (fsSpv && fs && job.outSpv[1]) *fsSpv = [NSData dataWithBytes:job.outSpv[1] length:job.outSpvLen[1]];
            NSData *metaCopy = (job.outMeta && job.outMetaLen) ? [NSData dataWithBytes:job.outMeta length:job.outMetaLen] : nil;
            if (vsMetaData && metaCopy) *vsMetaData = metaCopy;
            if (fsMetaData && fs && metaCopy) *fsMetaData = metaCopy;
        } else {
            rdna4x_translation_error(err, [NSString stringWithUTF8String:job.ebuf[0] ? job.ebuf : "ABI v5 render translation failed"]);
        }
        gm_xlate_v5_free_outputs(xl, &job);
        if (st == GARNET_XLATE_LEADER) {
            garnet_xlate_inflight_finish(&RDNA4R.xlateCtx.inflight, slot, ok ? 1 : 0,
                                         ok ? NULL : (job.ebuf[0] ? job.ebuf : "v5 render failed"));
        }
        return ok;
    }

    rdna4x_v4_linked_t *vLinked = NULL, *fLinked = NULL;
    size_t nVLinked = 0u, nFLinked = 0u;
    NSError *packErr = nil;
    if (!gm_pack_linked_array(vlk, &vLinked, &nVLinked, &packErr) ||
        !gm_pack_linked_array(flk, &fLinked, &nFLinked, &packErr)) {
        free(vLinked);
        free(fLinked);
        if (st == GARNET_XLATE_LEADER) {
            garnet_xlate_inflight_finish(&RDNA4R.xlateCtx.inflight, slot, 0,
                                         packErr.localizedDescription.UTF8String);
        }
        if (err) *err = packErr;
        return NO;
    }

    GMXlateRenderPairJob job;
    memset(&job, 0, sizeof(job));
    job.xl = xl;
    job.vAir = (const uint8_t *)vAir.bytes;
    job.vAirLen = vAir.length;
    job.vName = (vs.name ?: @"").UTF8String;
    job.vLinked = vLinked;
    job.nVLinked = nVLinked;
    job.fAir = fAir.length ? (const uint8_t *)fAir.bytes : NULL;
    job.fAirLen = fAir.length;
    job.fName = fs ? (fs.name ?: @"").UTF8String : NULL;
    job.fLinked = fLinked;
    job.nFLinked = nFLinked;
    job.prof = rdna4_v4_device_profile();
    job.copts.struct_size = (uint32_t)sizeof(job.copts);
    job.copts.version = RDNA4X_V4_ABI_VERSION;
    job.copts.flags = renderFlags;
    job.copts.raster_samples = samples;
    job.copts.color_format_count = maxColors;
    memcpy(job.copts.color_formats, colorFmts, sizeof(colorFmts));
    job.copts.depth_format = depthFmt;
    job.copts.stencil_format = stencilFmt;
    if (vdesc.layout_count || vdesc.attribute_count) job.copts.vertex_descriptor = &vdesc;
    job.rc = -1;

    (void)rdna4x_run_on_worker_stack(gm_xlate_render_pair_job_fn, &job);
    free(vLinked);
    free(fLinked);

    BOOL ok = (job.rc == 0 && job.vSpv != NULL && job.vSpvLen >= 20u && (!fs || (job.fSpv != NULL && job.fSpvLen >= 20u)));
    if (ok) {
        NSString *cacheDir = rdna4x_v4_user_dir();
        (void)rdna4x_v4_store_cache_entry(cacheDir.UTF8String, &RDNA4R.xlateCtx.memcache,
                                          vCacheKey.UTF8String, job.vSpv, job.vSpvLen,
                                          job.meta, job.metaLen, "v4-rv", NULL, 0u);
        if (fs && job.fSpv && job.fSpvLen) {
            (void)rdna4x_v4_store_cache_entry(cacheDir.UTF8String, &RDNA4R.xlateCtx.memcache,
                                              fCacheKey.UTF8String, job.fSpv, job.fSpvLen,
                                              job.meta, job.metaLen, "v4-rf", NULL, 0u);
        }
        if (vsSpv) *vsSpv = [NSData dataWithBytes:job.vSpv length:job.vSpvLen];
        if (fsSpv && fs && job.fSpv) *fsSpv = [NSData dataWithBytes:job.fSpv length:job.fSpvLen];
        NSData *metaCopy = (job.meta && job.metaLen) ? [NSData dataWithBytes:job.meta length:job.metaLen] : nil;
        if (vsMetaData && metaCopy) *vsMetaData = metaCopy;
        if (fsMetaData && fs && metaCopy) *fsMetaData = metaCopy;
    } else {
        rdna4x_translation_error(err, [NSString stringWithUTF8String:job.ebuf[0] ? job.ebuf : "ABI v4 render pair translation failed"]);
    }

    if (job.vSpv && xl->freep) xl->freep(job.vSpv, job.vSpvLen);
    if (job.fSpv && xl->freep) xl->freep(job.fSpv, job.fSpvLen);
    if (job.meta && xl->freep) xl->freep(job.meta, job.metaLen);

    if (st == GARNET_XLATE_LEADER) {
        garnet_xlate_inflight_finish(&RDNA4R.xlateCtx.inflight, slot, ok ? 1 : 0,
                                     ok ? NULL : (job.ebuf[0] ? job.ebuf : "render pair failed"));
    }
    return ok;
}

GARNET_INTERNAL BOOL rdna4x_v4_translate_render_pair(id descriptor,
                                                     NSData **vsSpv, NSData **fsSpv,
                                                     NSData **vsMetaData, NSData **fsMetaData,
                                                     NSError **err) {
    return rdna4x_v5_translate_render_pair_variant(descriptor, nil, vsSpv, fsSpv, vsMetaData, fsMetaData, err);
}

GARNET_INTERNAL BOOL rdna4x_v5_translate_tile_pipeline(id descriptor, id<MTLFunction> tileFn,
                                                       RDNA4LinkCtx *lctx, NSData *variantJson,
                                                       NSData **spvOut, NSData **metaDataOut,
                                                       NSError **err) {
    if (spvOut) *spvOut = nil;
    if (metaDataOut) *metaDataOut = nil;
    if (!tileFn) {
        if (err) *err = rdna4_err(41, @"tile pipeline descriptor missing tileFunction");
        return NO;
    }
    if (lctx && lctx->linkageError) { if (err) *err = lctx->linkageError; return NO; }
    NSData *air = rdna4_fn_bitcode_data(tileFn);
    if (!air.length) {
        if (err) *err = rdna4_err(41, @"tile function missing AIR bitcode");
        return NO;
    }
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(err);
    if (!xl) return NO;
    const rdna4x_v5_xlib *xl5 = rdna4x_v5_ensure_xlib();
    if (!xl5) {
        if (variantJson.length) {
            if (err) *err = rdna4_err(42, @"tile VariantKey requires gm2vrt pipeline compiler symbols in libgarnet_m2vrt");
            return NO;
        }
        return gm_v4_translate_stage_cached(tileFn, lctx, spvOut, metaDataOut, NULL, err);
    }

    uint32_t colorFmts[8] = { 0 };
    id cas = rdna4x_prop(descriptor, "colorAttachments");
    if (cas) {
        for (uint32_t i = 0u; i < 8u; ++i) {
            id ca = [cas respondsToSelector:@selector(objectAtIndexedSubscript:)] ? cas[i] : nil;
            if (!ca) continue;
            colorFmts[i] = (uint32_t)gm_v5_uint_prop(ca, "pixelFormat", 0u);
        }
    }
    const uint32_t samples     = (uint32_t)(gm_v5_uint_prop(descriptor, "rasterSampleCount", 1u) ?: 1u);
    const uint32_t matchTile   = rdna4x_bool_prop(descriptor, "threadgroupSizeMatchesTileSize") ? 1u : 0u;
    const uint32_t maxThreads  = (uint32_t)gm_v5_uint_prop(descriptor, "maxTotalThreadsPerThreadgroup", 0u);
    const uint32_t maxCs       = (uint32_t)(gm_v5_uint_prop(descriptor, "maxCallStackDepth", 1u) ?: 1u);
    const uint32_t flags       = gm_v4_stage_opt_flags(tileFn, lctx, air, NULL);

    NSString *baseSha = (lctx && lctx->lsha.length == 64u) ? lctx->lsha : rdna4_fn_sha(tileFn);
    if (baseSha.length != 64u) {
        if (err) *err = rdna4_err(41, @"failed to compute tile pipeline SHA");
        return NO;
    }
    char tileSha[65] = { 0 };
    {
        gm_sha256_ctx_t ctx;
        gm_sha256_init(&ctx);
        static const char kTag[] = ":v5-tile:";
        gm_sha256_update(&ctx, kTag, sizeof(kTag) - 1u);
        gm_sha256_update(&ctx, baseSha.UTF8String, 64u);
        gm_sha256_update(&ctx, colorFmts, sizeof(colorFmts));
        const uint32_t scal[5] = { samples, matchTile, maxThreads, maxCs, flags };
        gm_sha256_update(&ctx, scal, sizeof(scal));
        if (variantJson.length) gm_sha256_update(&ctx, variantJson.bytes, variantJson.length);
        uint8_t dig[32];
        gm_sha256_final(&ctx, dig);
        gm_hex_encode(dig, 32u, tileSha);
    }
    NSString *keyStr = [NSString stringWithUTF8String:tileSha];
    NSData *cached = rdna4_spv_lookup_raw(keyStr, NULL, 0u, NULL, NULL, metaDataOut, NULL);
    if (cached.length) {
        if (spvOut) *spvOut = cached;
        return YES;
    }

    GMV5StageLease lease;
    if (!gm_v5_stage_lease_prepare(xl, tileFn, air, lctx, &lease, err)) return NO;

    rdna4x_v5_device_profile_t prof5 = rdna4x_v5_device_profile();
    rdna4x_v5_tile_desc_t t5;
    memset(&t5, 0, sizeof(t5));
    t5.struct_size                         = (uint32_t)sizeof(t5);
    t5.version                             = RDNA4X_V5_ABI_VERSION;
    t5.flags                               = flags;
    t5.tile                                = lease.spec;
    memcpy(t5.color_formats, colorFmts, sizeof(t5.color_formats));
    t5.raster_sample_count                 = samples;
    t5.threadgroup_size_matches_tile_size  = matchTile;
    t5.max_total_threads_per_threadgroup   = maxThreads;
    t5.max_call_stack_depth                = maxCs;

    GMXlateV5Job job;
    memset(&job, 0, sizeof(job));
    job.xl5 = xl5;
    job.prof = &prof5;
    job.desc = &t5;
    job.variantJson = variantJson.length ? (const uint8_t *)variantJson.bytes : NULL;
    job.variantJsonLen = variantJson.length;
    job.kind = 1;
    job.rc = -1;
    (void)rdna4x_run_on_worker_stack(gm_xlate_v5_job_fn, &job);
    gm_v5_stage_lease_release(&lease);

    const BOOL ok = (job.rc == 0 && job.outSpv[0] != NULL && job.outSpvLen[0] >= 20u);
    if (ok) {
        NSString *cacheDir = rdna4x_v4_user_dir();
        (void)rdna4x_v4_store_cache_entry(cacheDir.UTF8String, &RDNA4R.xlateCtx.memcache,
                                          tileSha, job.outSpv[0], job.outSpvLen[0],
                                          job.outMeta, job.outMetaLen, "v5-tile", NULL, 0u);
        if (spvOut) *spvOut = [NSData dataWithBytes:job.outSpv[0] length:job.outSpvLen[0]];
        if (metaDataOut && job.outMeta && job.outMetaLen) {
            *metaDataOut = [NSData dataWithBytes:job.outMeta length:job.outMetaLen];
        }
    } else {
        rdna4x_translation_error(err, [NSString stringWithUTF8String:job.ebuf[0] ? job.ebuf : "ABI v5 tile translation failed"]);
    }
    gm_xlate_v5_free_outputs(xl, &job);
    return ok;
}


GARNET_INTERNAL BOOL rdna4x_v5_translate_mesh_pipeline(id descriptor,
                                                       id<MTLFunction> objFn, RDNA4LinkCtx *olk,
                                                       id<MTLFunction> meshFn, RDNA4LinkCtx *mlk,
                                                       id<MTLFunction> fragFn, RDNA4LinkCtx *flk,
                                                       NSData *variantJson,
                                                       NSData **objSpvOut, NSData **meshSpvOut,
                                                       NSData **fragSpvOut, NSData **metaDataOut,
                                                       NSError **err) {
    if (objSpvOut) *objSpvOut = nil;
    if (meshSpvOut) *meshSpvOut = nil;
    if (fragSpvOut) *fragSpvOut = nil;
    if (metaDataOut) *metaDataOut = nil;
    if (!meshFn) {
        if (err) *err = rdna4_err(41, @"mesh pipeline missing meshFunction");
        return NO;
    }
    if ((olk && olk->linkageError) || (mlk && mlk->linkageError) || (flk && flk->linkageError)) {
        if (err) *err = (olk && olk->linkageError) ? olk->linkageError : ((mlk && mlk->linkageError) ? mlk->linkageError : flk->linkageError);
        return NO;
    }
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(err);
    const rdna4x_v5_xlib *xl5 = rdna4x_v5_ensure_xlib();
    if (!xl || !xl5) return NO;

    NSData *oAir = objFn ? rdna4_fn_bitcode_data(objFn) : nil;
    NSData *mAir = rdna4_fn_bitcode_data(meshFn);
    NSData *fAir = fragFn ? rdna4_fn_bitcode_data(fragFn) : nil;
    if (!mAir.length || (objFn && !oAir.length) || (fragFn && !fAir.length)) {
        if (err) *err = rdna4_err(41, @"mesh pipeline stage missing AIR bitcode");
        return NO;
    }

    rdna4x_v5_color_attachment_t colorAtts[8];
    uint32_t maxColors = 0u;
    gm_v5_fill_color_attachments(descriptor, colorAtts, NULL, &maxColors);
    (void)maxColors;

    const BOOL rasterEnabled = [descriptor respondsToSelector:@selector(isRasterizationEnabled)]
        ? rdna4x_bool_prop(descriptor, "isRasterizationEnabled")
        : YES;
    const uint32_t depthFmt   = (uint32_t)gm_v5_uint_prop(descriptor, "depthAttachmentPixelFormat", 0u);
    const uint32_t stencilFmt = (uint32_t)gm_v5_uint_prop(descriptor, "stencilAttachmentPixelFormat", 0u);
    const uint32_t samples    = (uint32_t)(gm_v5_uint_prop(descriptor, "rasterSampleCount", 1u) ?: 1u);
    const uint32_t alphaCov   = rdna4x_bool_prop(descriptor, "isAlphaToCoverageEnabled") ? 1u : 0u;
    const uint32_t alphaOne   = rdna4x_bool_prop(descriptor, "isAlphaToOneEnabled") ? 1u : 0u;
    const uint32_t suppIcb    = rdna4x_bool_prop(descriptor, "supportIndirectCommandBuffers") ? 1u : 0u;
    const uint32_t rounding   = (uint32_t)gm_v5_uint_prop(descriptor, "textureWriteRoundingMode", 0u);
    const uint32_t maxObjTg   = (uint32_t)gm_v5_uint_prop(descriptor, "maxTotalThreadsPerObjectThreadgroup", 0u);
    const uint32_t maxMeshTg  = (uint32_t)gm_v5_uint_prop(descriptor, "maxTotalThreadsPerMeshThreadgroup", 0u);
    const uint32_t maxGrid    = (uint32_t)gm_v5_uint_prop(descriptor, "maxTotalThreadgroupsPerMeshGrid", 0u);
    const uint32_t objMultW   = rdna4x_bool_prop(descriptor, "objectThreadgroupSizeIsMultipleOfThreadExecutionWidth") ? 1u : 0u;
    const uint32_t meshMultW  = rdna4x_bool_prop(descriptor, "meshThreadgroupSizeIsMultipleOfThreadExecutionWidth") ? 1u : 0u;
    const uint32_t payloadLen = (uint32_t)gm_v5_uint_prop(descriptor, "payloadMemoryLength", 0u);
    const uint32_t maxAmp     = (uint32_t)(gm_v5_uint_prop(descriptor, "maxVertexAmplificationCount", 1u) ?: 1u);
    uint32_t flags = (uint32_t)gm_v4_stage_opt_flags(meshFn, mlk, mAir, NULL);
    if (objFn) flags |= (uint32_t)gm_v4_stage_opt_flags(objFn, olk, oAir, NULL);
    if (fragFn) flags |= (uint32_t)gm_v4_stage_opt_flags(fragFn, flk, fAir, NULL);
    flags = rdna4x_v4_apply_rasterization_opt(flags, rasterEnabled ? 1 : 0);

    NSString *oSha = objFn ? ((olk && olk->lsha.length == 64u) ? olk->lsha : rdna4_fn_sha(objFn)) : @"none";
    NSString *mSha = (mlk && mlk->lsha.length == 64u) ? mlk->lsha : rdna4_fn_sha(meshFn);
    NSString *fSha = fragFn ? ((flk && flk->lsha.length == 64u) ? flk->lsha : rdna4_fn_sha(fragFn)) : @"none";
    if (mSha.length != 64u) return NO;

    char meshKey[65] = { 0 };
    {
        gm_sha256_ctx_t ctx;
        gm_sha256_init(&ctx);
        static const char kTag[] = ":v5-mesh:";
        gm_sha256_update(&ctx, kTag, sizeof(kTag) - 1u);
        gm_sha256_update(&ctx, oSha.UTF8String, oSha.length);
        gm_sha256_update(&ctx, ":", 1u);
        gm_sha256_update(&ctx, mSha.UTF8String, mSha.length);
        gm_sha256_update(&ctx, ":", 1u);
        gm_sha256_update(&ctx, fSha.UTF8String, fSha.length);
        gm_sha256_update(&ctx, colorAtts, sizeof(colorAtts));
        const uint32_t scal[15] = {
            depthFmt, stencilFmt, samples, rasterEnabled ? 1u : 0u, alphaCov, alphaOne,
            suppIcb, rounding, maxObjTg, maxMeshTg, maxGrid, objMultW, meshMultW, payloadLen,
            maxAmp ^ flags
        };
        gm_sha256_update(&ctx, scal, sizeof(scal));
        if (variantJson.length) gm_sha256_update(&ctx, variantJson.bytes, variantJson.length);
        uint8_t dig[32];
        gm_sha256_final(&ctx, dig);
        gm_hex_encode(dig, 32u, meshKey);
    }

    char oHex[65], mHex[65], fHex[65], tmp[80];
    int n0 = snprintf(tmp, sizeof(tmp), "mo:%s", meshKey); gm_sha256_hex(tmp, (size_t)(n0 > 0 ? n0 : 0), oHex);
    int n1 = snprintf(tmp, sizeof(tmp), "mm:%s", meshKey); gm_sha256_hex(tmp, (size_t)(n1 > 0 ? n1 : 0), mHex);
    int n2 = snprintf(tmp, sizeof(tmp), "mf:%s", meshKey); gm_sha256_hex(tmp, (size_t)(n2 > 0 ? n2 : 0), fHex);
    NSString *oK = [NSString stringWithUTF8String:oHex];
    NSString *mK = [NSString stringWithUTF8String:mHex];
    NSString *fK = [NSString stringWithUTF8String:fHex];

    NSData *hitMeta = nil;
    NSData *hitM = rdna4_spv_lookup_raw(mK, NULL, 0u, NULL, NULL, &hitMeta, NULL);
    NSData *hitO = objFn ? rdna4_spv_lookup_raw(oK, NULL, 0u, NULL, NULL, NULL, NULL) : nil;
    NSData *hitF = fragFn ? rdna4_spv_lookup_raw(fK, NULL, 0u, NULL, NULL, NULL, NULL) : nil;
    if (hitM.length && (!objFn || hitO.length) && (!fragFn || hitF.length) && hitMeta.length) {
        if (objSpvOut) *objSpvOut = hitO;
        if (meshSpvOut) *meshSpvOut = hitM;
        if (fragSpvOut) *fragSpvOut = hitF;
        if (metaDataOut) *metaDataOut = hitMeta;
        return YES;
    }

    GMV5StageLease oLease, mLease, fLease;
    memset(&oLease, 0, sizeof(oLease));
    memset(&mLease, 0, sizeof(mLease));
    memset(&fLease, 0, sizeof(fLease));
    if ((objFn && !gm_v5_stage_lease_prepare(xl, objFn, oAir, olk, &oLease, err)) ||
        !gm_v5_stage_lease_prepare(xl, meshFn, mAir, mlk, &mLease, err) ||
        (fragFn && !gm_v5_stage_lease_prepare(xl, fragFn, fAir, flk, &fLease, err))) {
        gm_v5_stage_lease_release(&oLease);
        gm_v5_stage_lease_release(&mLease);
        gm_v5_stage_lease_release(&fLease);
        return NO;
    }

    rdna4x_v5_device_profile_t prof5 = rdna4x_v5_device_profile();
    rdna4x_v5_mesh_desc_t m5;
    memset(&m5, 0, sizeof(m5));
    m5.struct_size                         = (uint32_t)sizeof(m5);
    m5.version                             = RDNA4X_V5_ABI_VERSION;
    m5.flags                               = flags;
    if (objFn) m5.object                   = oLease.spec;
    m5.mesh                                = mLease.spec;
    if (fragFn) m5.fragment                = fLease.spec;
    memcpy(m5.color_attachments, colorAtts, sizeof(m5.color_attachments));
    m5.depth_format                        = depthFmt;
    m5.stencil_format                      = stencilFmt;
    m5.raster_sample_count                 = samples;
    m5.rasterization_enabled               = rasterEnabled ? 1u : 0u;
    m5.alpha_to_coverage                   = alphaCov;
    m5.alpha_to_one                        = alphaOne;
    m5.support_icb                         = suppIcb;
    m5.texture_write_rounding_mode         = rounding;
    m5.max_total_threads_per_object_tg     = maxObjTg;
    m5.max_total_threads_per_mesh_tg       = maxMeshTg;
    m5.max_total_threadgroups_per_mesh_grid = maxGrid;
    m5.obj_tg_multiple_of_exec_width       = objMultW;
    m5.mesh_tg_multiple_of_exec_width      = meshMultW;
    m5.payload_memory_length               = payloadLen;
    m5.max_vertex_amplification_count      = maxAmp;

    GMXlateV5Job job;
    memset(&job, 0, sizeof(job));
    job.xl5 = xl5;
    job.prof = &prof5;
    job.desc = &m5;
    job.variantJson = variantJson.length ? (const uint8_t *)variantJson.bytes : NULL;
    job.variantJsonLen = variantJson.length;
    job.kind = 2;
    job.rc = -1;
    (void)rdna4x_run_on_worker_stack(gm_xlate_v5_job_fn, &job);

    gm_v5_stage_lease_release(&oLease);
    gm_v5_stage_lease_release(&mLease);
    gm_v5_stage_lease_release(&fLease);

    const BOOL ok = (job.rc == 0 && job.outSpv[1] != NULL && job.outSpvLen[1] >= 20u &&
                     (!objFn || (job.outSpv[0] != NULL && job.outSpvLen[0] >= 20u)) &&
                     (!fragFn || (job.outSpv[2] != NULL && job.outSpvLen[2] >= 20u)));
    if (ok) {
        NSString *cacheDir = rdna4x_v4_user_dir();
        if (objFn && job.outSpv[0]) {
            (void)rdna4x_v4_store_cache_entry(cacheDir.UTF8String, &RDNA4R.xlateCtx.memcache,
                                              oHex, job.outSpv[0], job.outSpvLen[0],
                                              job.outMeta, job.outMetaLen, "v5-mo", NULL, 0u);
        }
        (void)rdna4x_v4_store_cache_entry(cacheDir.UTF8String, &RDNA4R.xlateCtx.memcache,
                                          mHex, job.outSpv[1], job.outSpvLen[1],
                                          job.outMeta, job.outMetaLen, "v5-mm", NULL, 0u);
        if (fragFn && job.outSpv[2]) {
            (void)rdna4x_v4_store_cache_entry(cacheDir.UTF8String, &RDNA4R.xlateCtx.memcache,
                                              fHex, job.outSpv[2], job.outSpvLen[2],
                                              job.outMeta, job.outMetaLen, "v5-mf", NULL, 0u);
        }
        if (objSpvOut && objFn && job.outSpv[0]) *objSpvOut = [NSData dataWithBytes:job.outSpv[0] length:job.outSpvLen[0]];
        if (meshSpvOut) *meshSpvOut = [NSData dataWithBytes:job.outSpv[1] length:job.outSpvLen[1]];
        if (fragSpvOut && fragFn && job.outSpv[2]) *fragSpvOut = [NSData dataWithBytes:job.outSpv[2] length:job.outSpvLen[2]];
        if (metaDataOut && job.outMeta && job.outMetaLen) {
            *metaDataOut = [NSData dataWithBytes:job.outMeta length:job.outMetaLen];
        }
    } else {
        rdna4x_translation_error(err, [NSString stringWithUTF8String:job.ebuf[0] ? job.ebuf : "ABI v5 mesh translation failed"]);
    }
    gm_xlate_v5_free_outputs(xl, &job);
    return ok;
}


GARNET_INTERNAL BOOL rdna4x_v5_translate_compute_variant(id fn, RDNA4LinkCtx *lctx,
                                                         id descriptorOrNil, uint32_t extraOpts,
                                                         NSData *variantJson,
                                                         NSData **spvOut, NSData **metaDataOut,
                                                         NSDictionary **metaOut, NSError **err) {
    if (spvOut) *spvOut = nil;
    if (metaDataOut) *metaDataOut = nil;
    if (metaOut) *metaOut = nil;
    if (!fn) {
        rdna4x_translation_error(err, @"compute variant missing function");
        return NO;
    }
    if (lctx && lctx->linkageError) {
        if (err) *err = lctx->linkageError;
        return NO;
    }
    const rdna4x_v5_xlib *xl5 = rdna4x_v5_ensure_xlib();
    if (!xl5) {
        if (variantJson.length) {
            rdna4x_translation_error(err, @"compute VariantKey requires gm2vrt pipeline compiler symbols in libgarnet_m2vrt");
            return NO;
        }
        return gm_v4_translate_compute_with_extra_opt(fn, lctx, extraOpts, ":v4-var",
                                                      spvOut, metaDataOut, metaOut, err);
    }
    NSData *air = rdna4_fn_bitcode_data(fn);
    if (!air.length) {
        rdna4x_translation_error(err, @"compute function missing AIR bitcode");
        return NO;
    }
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(err);
    if (!xl) return NO;

    const uint32_t rtOpts = gm_v4_stage_opt_flags(fn, lctx, air, NULL) | extraOpts;
    const uint32_t maxThreads = (uint32_t)gm_v5_uint_prop(descriptorOrNil, "maxTotalThreadsPerThreadgroup", 0u);
    const uint32_t tgMultW    = rdna4x_bool_prop(descriptorOrNil, "threadgroupSizeIsMultipleOfThreadExecutionWidth") ? 1u : 0u;
    const uint32_t suppIcb    = rdna4x_bool_prop(descriptorOrNil, "supportIndirectCommandBuffers") ? 1u : 0u;
    const uint32_t maxCs      = (uint32_t)(gm_v5_uint_prop(descriptorOrNil, "maxCallStackDepth", 1u) ?: 1u);
    const uint32_t openCl     = ((rtOpts & RDNA4X_V4_OPT_OPENCL_MODE) || rdna4x_bool_prop(descriptorOrNil, "openCLModeEnabled")) ? 1u : 0u;

    NSString *baseSha = (lctx && lctx->lsha.length == 64u) ? lctx->lsha : rdna4_fn_sha_with_opts(fn, extraOpts);
    if (baseSha.length != 64u) {
        rdna4x_translation_error(err, @"failed to compute ABI v5 compute variant SHA");
        return NO;
    }
    char cSha[65] = { 0 };
    {
        gm_sha256_ctx_t ctx;
        gm_sha256_init(&ctx);
        static const char kTag[] = ":v5-comp:";
        gm_sha256_update(&ctx, kTag, sizeof(kTag) - 1u);
        gm_sha256_update(&ctx, baseSha.UTF8String, 64u);
        const uint32_t scal[6] = { rtOpts, maxThreads, tgMultW, suppIcb, maxCs, openCl };
        gm_sha256_update(&ctx, scal, sizeof(scal));
        if (variantJson.length) gm_sha256_update(&ctx, variantJson.bytes, variantJson.length);
        uint8_t dig[32];
        gm_sha256_final(&ctx, dig);
        gm_hex_encode(dig, 32u, cSha);
    }
    NSString *keyStr = [NSString stringWithUTF8String:cSha];
    NSData *cached = rdna4_spv_lookup_raw(keyStr, NULL, 0u, NULL, NULL, metaDataOut, metaOut);
    if (cached.length) {
        if (spvOut) *spvOut = cached;
        return YES;
    }

    GMV5StageLease lease;
    if (!gm_v5_stage_lease_prepare(xl, fn, air, lctx, &lease, err)) return NO;

    rdna4x_v4_vertex_descriptor_t stageVdesc;
    memset(&stageVdesc, 0, sizeof(stageVdesc));
    const rdna4x_v4_vertex_descriptor_t *stageVdescPtr = NULL;
    if (lctx && lctx->hasStageInput &&
        (lctx->stageInputLayoutCount > 0u || lctx->stageInputAttrCount > 0u)) {
        stageVdesc.struct_size = (uint32_t)sizeof(stageVdesc);
        stageVdesc.layout_count = lctx->stageInputLayoutCount;
        stageVdesc.attribute_count = lctx->stageInputAttrCount;
        stageVdesc.reserved = lctx->stageInputReserved;
        if (stageVdesc.layout_count) stageVdesc.layouts = lctx->stageInputLayouts;
        if (stageVdesc.attribute_count) stageVdesc.attributes = lctx->stageInputAttrs;
        stageVdescPtr = &stageVdesc;
    }

    rdna4x_v5_device_profile_t prof5 = rdna4x_v5_device_profile();
    rdna4x_v5_compute_desc_t c5;
    memset(&c5, 0, sizeof(c5));
    c5.struct_size                       = (uint32_t)sizeof(c5);
    c5.version                           = RDNA4X_V5_ABI_VERSION;
    c5.flags                             = rtOpts;
    c5.kernel                            = lease.spec;
    c5.stage_input                       = stageVdescPtr;
    c5.max_total_threads_per_threadgroup = maxThreads;
    c5.tg_size_is_multiple_of_exec_width = tgMultW;
    c5.support_icb                       = suppIcb;
    c5.max_call_stack_depth              = maxCs;
    c5.open_cl_mode                      = openCl;

    GMXlateV5Job job;
    memset(&job, 0, sizeof(job));
    job.xl5 = xl5;
    job.prof = &prof5;
    job.desc = &c5;
    job.variantJson = variantJson.length ? (const uint8_t *)variantJson.bytes : NULL;
    job.variantJsonLen = variantJson.length;
    job.kind = 3;
    job.rc = -1;
    (void)rdna4x_run_on_worker_stack(gm_xlate_v5_job_fn, &job);
    gm_v5_stage_lease_release(&lease);

    const BOOL ok = (job.rc == 0 && job.outSpv[0] != NULL && job.outSpvLen[0] >= 20u);
    if (ok) {
        NSString *cacheDir = rdna4x_v4_user_dir();
        (void)rdna4x_v4_store_cache_entry(cacheDir.UTF8String, &RDNA4R.xlateCtx.memcache,
                                          cSha, job.outSpv[0], job.outSpvLen[0],
                                          job.outMeta, job.outMetaLen, "v5-comp", NULL, 0u);
        if (spvOut) *spvOut = [NSData dataWithBytes:job.outSpv[0] length:job.outSpvLen[0]];
        NSData *metaCopy = (job.outMeta && job.outMetaLen)
            ? [NSData dataWithBytes:job.outMeta length:job.outMetaLen] : nil;
        if (metaDataOut && metaCopy) *metaDataOut = metaCopy;
        if (metaOut && metaCopy.length) {
            id parsed = [NSJSONSerialization JSONObjectWithData:metaCopy options:0 error:NULL];
            if ([parsed isKindOfClass:[NSDictionary class]]) *metaOut = (NSDictionary *)parsed;
        }
    } else {
        rdna4x_translation_error(err, [NSString stringWithUTF8String:job.ebuf[0] ? job.ebuf : "ABI v5 compute variant failed"]);
    }
    gm_xlate_v5_free_outputs(xl, &job);
    return ok;
}

GARNET_INTERNAL void rdna4x_v5_parse_facts_from_meta(NSData *metaData,
                                                     rdna4x_v5_runtime_facts_t *outFacts) {
    if (!outFacts) return;
    memset(outFacts, 0, sizeof(*outFacts));
    if (!metaData.length) return;
    (void)rdna4x_v5_runtime_facts_parse((const char *)metaData.bytes, metaData.length, outFacts);
}

static const char *gm_v5_pixel_format_serde_name(MTLPixelFormat pf) {
    switch ((uint32_t)pf) {
        case 1u:   return "A8Unorm";
        case 10u:  return "R8Unorm";
        case 11u:  return "R8UnormSRGB";
        case 12u:  return "R8Snorm";
        case 13u:  return "R8Uint";
        case 14u:  return "R8Sint";
        case 20u:  return "R16Unorm";
        case 22u:  return "R16Snorm";
        case 23u:  return "R16Uint";
        case 24u:  return "R16Sint";
        case 25u:  return "R16Float";
        case 30u:  return "RG8Unorm";
        case 31u:  return "RG8UnormSRGB";
        case 32u:  return "RG8Snorm";
        case 33u:  return "RG8Uint";
        case 34u:  return "RG8Sint";
        case 40u:  return "B5G6R5Unorm";
        case 41u:  return "A1BGR5Unorm";
        case 42u:  return "ABGR4Unorm";
        case 43u:  return "BGR5A1Unorm";
        case 53u:  return "R32Uint";
        case 54u:  return "R32Sint";
        case 55u:  return "R32Float";
        case 60u:  return "RG16Unorm";
        case 62u:  return "RG16Snorm";
        case 63u:  return "RG16Uint";
        case 64u:  return "RG16Sint";
        case 65u:  return "RG16Float";
        case 70u:  return "RGBA8Unorm";
        case 71u:  return "RGBA8UnormSRGB";
        case 72u:  return "RGBA8Snorm";
        case 73u:  return "RGBA8Uint";
        case 74u:  return "RGBA8Sint";
        case 80u:  return "BGRA8Unorm";
        case 81u:  return "BGRA8UnormSRGB";
        case 90u:  return "RGB10A2Unorm";
        case 91u:  return "RGB10A2Uint";
        case 92u:  return "RG11B10Float";
        case 93u:  return "RGB9E5Float";
        case 94u:  return "BGR10A2Unorm";
        case 103u: return "RG32Uint";
        case 104u: return "RG32Sint";
        case 105u: return "RG32Float";
        case 110u: return "RGBA16Unorm";
        case 112u: return "RGBA16Snorm";
        case 113u: return "RGBA16Uint";
        case 114u: return "RGBA16Sint";
        case 115u: return "RGBA16Float";
        case 123u: return "RGBA32Uint";
        case 124u: return "RGBA32Sint";
        case 125u: return "RGBA32Float";
        case 552u: return "BGRA10XR";
        case 553u: return "BGRA10XRSRGB";
        case 554u: return "BGR10XR";
        case 555u: return "BGR10XRSRGB";
        default:   return NULL;
    }
}

static inline RDNA4Texture *gm_v5_bound_texture(const gm_stage_slots_t *slots,
                                                 const RDNA4StageState *st,
                                                 id dev, uint32_t idx) {
    if (st && idx < 128u) {
        const BOOL has = (idx < 64u) ? (((st->texMaskLo >> idx) & 1ull) != 0ull)
                                     : (((st->texMaskHi >> (idx - 64u)) & 1ull) != 0ull);
        if (has && st->tex[idx]) return st->tex[idx];
    }
    if (slots && idx < GM_STAGE_MAX_TEXS && slots->tex_res_ids[idx] != 0ull) {
        return rdna4_v4_lookup_texture(slots->tex_res_ids[idx], dev);
    }
    return nil;
}

static inline RDNA4SamplerState *gm_v5_bound_sampler(const gm_stage_slots_t *slots,
                                                      const RDNA4StageState *st,
                                                      id dev, uint32_t idx) {
    if (st && idx < 16u && ((st->smpMask >> idx) & 1u) && st->smp[idx]) {
        return st->smp[idx];
    }
    if (slots && idx < GM_STAGE_MAX_SAMPS && slots->samp_res_ids[idx] != 0ull) {
        return rdna4_v4_lookup_sampler(slots->samp_res_ids[idx], dev);
    }
    return nil;
}

typedef struct {
    rdna4x_v5_fact_slot_t srgbTex[RDNA4X_V5_MAX_FACT_SLOTS];       size_t nSrgbTex;
    rdna4x_v5_fact_slot_t srgbStorage[RDNA4X_V5_MAX_FACT_SLOTS];   size_t nSrgbStorage;
    rdna4x_v5_fact_slot_t texParts[RDNA4X_V5_MAX_FACT_SLOTS];      uint32_t texPartsVal[RDNA4X_V5_MAX_FACT_SLOTS]; size_t nTexParts;
    rdna4x_v5_fact_slot_t exRange[RDNA4X_V5_MAX_FACT_SLOTS];       uint32_t exRangePf[RDNA4X_V5_MAX_FACT_SLOTS];   size_t nExRange;
    rdna4x_v5_fact_slot_t swizStorage[RDNA4X_V5_MAX_FACT_SLOTS];   size_t nSwizStorage;
    rdna4x_v5_fact_slot_t cubicSamp[RDNA4X_V5_MAX_FACT_SLOTS];     uint32_t cubicWord[RDNA4X_V5_MAX_FACT_SLOTS];   size_t nCubicSamp;
    rdna4x_v5_fact_slot_t crossClass[RDNA4X_V5_MAX_FACT_SLOTS];    uint32_t crossTy[RDNA4X_V5_MAX_FACT_SLOTS];     size_t nCrossClass;
    rdna4x_v5_fact_slot_t anisoSamp[RDNA4X_V5_MAX_FACT_SLOTS];     size_t nAnisoSamp;
    rdna4x_v5_fact_slot_t clLines[RDNA4X_V5_MAX_FACT_SLOTS];       size_t nClLines;
} GMV5SlotCollect;

static int gm_v5_fact_slot_cmp(const rdna4x_v5_fact_slot_t *a, const rdna4x_v5_fact_slot_t *b) {
    if (a->stage != b->stage) return (a->stage < b->stage) ? -1 : 1;
    if (a->slot_class != b->slot_class) return (a->slot_class < b->slot_class) ? -1 : 1;
    if (a->slot_index != b->slot_index) return (a->slot_index < b->slot_index) ? -1 : 1;
    return 0;
}

static void gm_v5_slot_append_unique(rdna4x_v5_fact_slot_t *arr, uint32_t *vals, size_t *cnt,
                                     const rdna4x_v5_fact_slot_t *s, uint32_t val) {
    for (size_t i = 0u; i < *cnt; ++i) {
        if (gm_v5_fact_slot_cmp(&arr[i], s) == 0) return;
    }
    if (*cnt >= RDNA4X_V5_MAX_FACT_SLOTS) return;
    size_t pos = *cnt;
    while (pos > 0u && gm_v5_fact_slot_cmp(&arr[pos - 1u], s) > 0) {
        arr[pos] = arr[pos - 1u];
        if (vals) vals[pos] = vals[pos - 1u];
        --pos;
    }
    arr[pos] = *s;
    if (vals) vals[pos] = val;
    (*cnt)++;
}

static void gm_v5_collect_slot_facts(const rdna4x_v5_runtime_facts_t *facts,
                                     const gm_stage_slots_t *vslots, const gm_stage_slots_t *fslots,
                                     const gm_stage_slots_t *kslots,
                                     const RDNA4StageState *vst, const RDNA4StageState *fst,
                                     const RDNA4StageState *kst,
                                     id dev, GMV5SlotCollect *c) {
    memset(c, 0, sizeof(*c));
    if (!facts || facts->nslots == 0u) return;
    const uint32_t maxTexelElms = RDNA4R.lim.maxTexelBufferElements ?: (128u * 1024u * 1024u);
    for (uint32_t i = 0u; i < facts->nslots; ++i) {
        const rdna4x_v5_fact_slot_t *fs = &facts->slots[i];
        const gm_stage_slots_t *slots =
            (fs->stage == RDNA4X_V4_STAGE_VERTEX) ? vslots :
            (fs->stage == RDNA4X_V4_STAGE_FRAGMENT) ? fslots :
            (fs->stage == RDNA4X_V4_STAGE_KERNEL) ? kslots : NULL;
        const RDNA4StageState *st =
            (fs->stage == RDNA4X_V4_STAGE_VERTEX) ? vst :
            (fs->stage == RDNA4X_V4_STAGE_FRAGMENT) ? fst :
            (fs->stage == RDNA4X_V4_STAGE_KERNEL) ? kst : NULL;
        if (fs->slot_class == RDNA4X_V4_SLOT_TEXTURE) {
            RDNA4Texture *tex = gm_v5_bound_texture(slots, st, dev, fs->slot_index);
            if (!tex) continue;
            const uint32_t pf = (uint32_t)tex->_pf;
            const gm_fmt_info_t *fi = gm_fmt_lookup(pf);
            const uint64_t bit = (fs->fact_bit < 64u) ? (UINT64_C(1) << fs->fact_bit) : 0ull;
            const VkFormat actualVkFmt = tex->_fmt ? tex->_fmt->vk : VK_FORMAT_UNDEFINED;
            if (bit == RDNA4X_V5_FACT_SRGB_TEXTURE && fi && fi->is_srgb && actualVkFmt != fi->vk_fmt) {
                gm_v5_slot_append_unique(c->srgbTex, NULL, &c->nSrgbTex, fs, 0u);
            } else if (bit == RDNA4X_V5_FACT_SRGB_STORAGE && fi && fi->is_srgb) {
                gm_v5_slot_append_unique(c->srgbStorage, NULL, &c->nSrgbStorage, fs, 0u);
            } else if (bit == RDNA4X_V5_FACT_TEXEL_BUFFER_PARTS && [tex rdna4IsTexel] &&
                       tex->_w > maxTexelElms) {
                uint32_t parts = (uint32_t)((tex->_w + maxTexelElms - 1u) / maxTexelElms);
                if (parts > 1u) gm_v5_slot_append_unique(c->texParts, c->texPartsVal, &c->nTexParts, fs, parts);
            } else if (bit == RDNA4X_V5_FACT_TEXTURE_SWIZZLE &&
                       (tex->_swz.red != MTLTextureSwizzleRed ||
                        tex->_swz.green != MTLTextureSwizzleGreen ||
                        tex->_swz.blue != MTLTextureSwizzleBlue ||
                        tex->_swz.alpha != MTLTextureSwizzleAlpha)) {
                gm_v5_slot_append_unique(c->swizStorage, NULL, &c->nSwizStorage, fs, 0u);
            } else if (bit == RDNA4X_V5_FACT_OPENCL_LINE_TEXTURE &&
                       (tex->_tt == MTLTextureType1D || tex->_tt == MTLTextureType1DArray)) {
                gm_v5_slot_append_unique(c->clLines, NULL, &c->nClLines, fs, 0u);
            } else if (bit == RDNA4X_V5_FACT_CROSS_CLASS_READS && fi) {
                uint32_t actualClass = RDNA4X_V5_SAMPLED_FLOAT;
                if (fi->kind == GM_FMT_KIND_UINT) actualClass = RDNA4X_V5_SAMPLED_UINT;
                else if (fi->kind == GM_FMT_KIND_SINT) actualClass = RDNA4X_V5_SAMPLED_SINT;
                if (actualClass != fs->flags) {
                    gm_v5_slot_append_unique(c->crossClass, c->crossTy, &c->nCrossClass, fs, actualClass);
                }
            } else if (pf == 552u || pf == 553u || pf == 554u || pf == 555u) {
                gm_v5_slot_append_unique(c->exRange, c->exRangePf, &c->nExRange, fs, pf);
            }
        } else if (fs->slot_class == RDNA4X_V4_SLOT_SAMPLER) {
            RDNA4SamplerState *smp = gm_v5_bound_sampler(slots, st, dev, fs->slot_index);
            if (!smp) continue;
            const uint32_t sword = (uint32_t)(smp->_v4ResId >> 32u);
            const uint64_t bit = (fs->fact_bit < 64u) ? (UINT64_C(1) << fs->fact_bit) : 0ull;
            if (bit == RDNA4X_V5_FACT_CUBIC_SAMPLER && (sword & RDNA4X_V5_SAMPLER_WORD_CUBIC)) {
                gm_v5_slot_append_unique(c->cubicSamp, c->cubicWord, &c->nCubicSamp, fs,
                                         sword & RDNA4X_V5_SAMPLER_WORD_CUBIC_STATE);
            } else if (bit == RDNA4X_V5_FACT_ANISOTROPIC_SAMPLER &&
                       (sword & RDNA4X_V5_SAMPLER_WORD_ANISOTROPIC)) {
                gm_v5_slot_append_unique(c->anisoSamp, NULL, &c->nAnisoSamp, fs, 0u);
            }
        }
    }
}

static void gm_v5_emit_collected_slots(rdna4x_v5_variant_json_t *j, const GMV5SlotCollect *c,
                                       BOOL *anyOut) {
    if (c->nSrgbTex > 0u) {
        rdna4x_v5_vj_slot_set(j, "srgb_textures", c->srgbTex, c->nSrgbTex);
        *anyOut = YES;
    }
    if (c->nSrgbStorage > 0u) {
        rdna4x_v5_vj_slot_set(j, "srgb_storage", c->srgbStorage, c->nSrgbStorage);
        *anyOut = YES;
    }
    if (c->nTexParts > 0u) {
        rdna4x_v5_vj_key(j, "texel_buffer_parts");
        rdna4x_v5_vj_appendf(j, "[");
        for (size_t i = 0u; i < c->nTexParts; ++i) {
            rdna4x_v5_vj_appendf(j, "%s[", i ? "," : "");
            rdna4x_v5_vj_slot_ref(j, c->texParts[i].stage, c->texParts[i].slot_class, c->texParts[i].slot_index);
            rdna4x_v5_vj_appendf(j, ",%u]", c->texPartsVal[i]);
        }
        rdna4x_v5_vj_appendf(j, "]");
        *anyOut = YES;
    }
    if (c->nExRange > 0u) {
        rdna4x_v5_vj_key(j, "extended_range");
        rdna4x_v5_vj_appendf(j, "[");
        for (size_t i = 0u; i < c->nExRange; ++i) {
            const uint32_t pf = c->exRangePf[i];
            const BOOL isSrgb = (pf == 553u || pf == 555u);
            const char *varName = (pf == 552u || pf == 553u) ? "Bgra10" : "Bgr10";
            rdna4x_v5_vj_appendf(j, "%s[", i ? "," : "");
            rdna4x_v5_vj_slot_ref(j, c->exRange[i].stage, c->exRange[i].slot_class, c->exRange[i].slot_index);
            rdna4x_v5_vj_appendf(j, ",{\"%s\":{\"srgb\":%s}}]", varName, isSrgb ? "true" : "false");
        }
        rdna4x_v5_vj_appendf(j, "]");
        *anyOut = YES;
    }
    if (c->nSwizStorage > 0u) {
        rdna4x_v5_vj_slot_set(j, "swizzled_storage", c->swizStorage, c->nSwizStorage);
        *anyOut = YES;
    }
    if (c->nCubicSamp > 0u) {
        rdna4x_v5_vj_key(j, "cubic_samplers");
        rdna4x_v5_vj_appendf(j, "[");
        for (size_t i = 0u; i < c->nCubicSamp; ++i) {
            rdna4x_v5_vj_appendf(j, "%s[", i ? "," : "");
            rdna4x_v5_vj_slot_ref(j, c->cubicSamp[i].stage, c->cubicSamp[i].slot_class, c->cubicSamp[i].slot_index);
            rdna4x_v5_vj_appendf(j, ",%u]", c->cubicWord[i]);
        }
        rdna4x_v5_vj_appendf(j, "]");
        *anyOut = YES;
    }
    if (c->nCrossClass > 0u) {
        rdna4x_v5_vj_key(j, "cross_class");
        rdna4x_v5_vj_appendf(j, "[");
        for (size_t i = 0u; i < c->nCrossClass; ++i) {
            rdna4x_v5_vj_appendf(j, "%s[", i ? "," : "");
            rdna4x_v5_vj_slot_ref(j, c->crossClass[i].stage, c->crossClass[i].slot_class, c->crossClass[i].slot_index);
            rdna4x_v5_vj_appendf(j, ",\"%s\"]", rdna4x_v5_sampled_type_name(c->crossTy[i]));
        }
        rdna4x_v5_vj_appendf(j, "]");
        *anyOut = YES;
    }
    if (c->nAnisoSamp > 0u) {
        rdna4x_v5_vj_slot_set(j, "anisotropic_samplers", c->anisoSamp, c->nAnisoSamp);
        *anyOut = YES;
    }
    if (c->nClLines > 0u) {
        rdna4x_v5_vj_slot_set(j, "open_cl_lines", c->clLines, c->nClLines);
        *anyOut = YES;
    }
}

static NSData *gm_v5_finish_variant_json(rdna4x_v5_variant_json_t *j, BOOL any) {
    if (!any || rdna4x_v5_vj_end(j) != 0) return nil;
    return [NSData dataWithBytes:j->buf length:j->len];
}

GARNET_INTERNAL NSData *rdna4x_v5_build_compute_variant_json(const rdna4x_v5_runtime_facts_t *facts,
                                                            const gm_stage_slots_t *slots,
                                                            const RDNA4StageState *st,
                                                            id dev,
                                                            BOOL wantPartialTg,
                                                            BOOL wantEmulatedSimd,
                                                            BOOL wantFolded) {
    if (!facts || (facts->mask == 0ull && !wantFolded) ||
        !rdna4x_v5_variants_enabled(garnet_getenv("GARNET_M2V_VARIANTS"))) {
        return nil;
    }
    GMV5SlotCollect c;
    gm_v5_collect_slot_facts(facts, NULL, NULL, slots, NULL, NULL, st, dev, &c);
    const BOOL needPartial = wantPartialTg && ((facts->mask & RDNA4X_V5_FACT_PARTIAL_THREADGROUPS) != 0ull);
    const BOOL needEmuSimd = wantEmulatedSimd && ((facts->mask & RDNA4X_V5_FACT_SIMDGROUP_EMULATION) != 0ull);
    const BOOL needAddrFt  = ((facts->mask & RDNA4X_V5_FACT_FUNCTION_TABLE_RANGE) != 0ull) &&
                             (RDNA4R.lim.maxStorageBufferRange > 0u &&
                              facts->payload_bytes > RDNA4R.lim.maxStorageBufferRange);

    rdna4x_v5_variant_json_t j;
    rdna4x_v5_vj_begin(&j);
    BOOL any = NO;
    if (needEmuSimd) { rdna4x_v5_vj_bool(&j, "emulated_simdgroups", 1); any = YES; }
    if (needPartial) { rdna4x_v5_vj_bool(&j, "partial_threadgroups", 1); any = YES; }
    if (wantFolded)  { rdna4x_v5_vj_bool(&j, "folded_groups", 1); any = YES; }
    if (needAddrFt)  { rdna4x_v5_vj_bool(&j, "addressed_function_tables", 1); any = YES; }
    gm_v5_emit_collected_slots(&j, &c, &any);
    return gm_v5_finish_variant_json(&j, any);
}

GARNET_INTERNAL NSData *rdna4x_v5_build_render_variant_json(const rdna4x_v5_runtime_facts_t *facts,
                                                           uint32_t psoColorMask,
                                                           const MTLPixelFormat psoColorFmts[8],
                                                           uint32_t passColorMask,
                                                           const MTLPixelFormat passColorFmts[8],
                                                           const gm_stage_slots_t *vslots,
                                                           const gm_stage_slots_t *fslots,
                                                           const RDNA4StageState *vst,
                                                           const RDNA4StageState *fst,
                                                           id dev,
                                                           BOOL depthClampActive,
                                                           uint32_t provokingFlags,
                                                           uint32_t ampFlags,
                                                           BOOL regionViewports) {
    if (!facts || facts->mask == 0ull || !rdna4x_v5_variants_enabled(garnet_getenv("GARNET_M2V_VARIANTS"))) {
        return nil;
    }
    GMV5SlotCollect c;
    gm_v5_collect_slot_facts(facts, vslots, fslots, NULL, vst, fst, NULL, dev, &c);

    rdna4x_v5_variant_json_t j;
    rdna4x_v5_vj_begin(&j);
    BOOL any = NO;

    if ((facts->mask & RDNA4X_V5_FACT_AMPLIFICATION_DRAWS) && (ampFlags & 1u)) {
        rdna4x_v5_vj_amp_draws(&j, (ampFlags & 2u) ? 1 : 0, (ampFlags & 4u) ? 1 : 0);
        any = YES;
    }
    if ((facts->mask & RDNA4X_V5_FACT_ZEROED_DROPPED_COLORS) && facts->color_write_mask != 0u) {
        uint32_t zIdx[8]; const char *zNames[8]; size_t nz = 0u;
        uint32_t dIdx[8]; size_t nd = 0u;
        for (uint32_t ci = 0u; ci < 8u; ++ci) {
            if (!((facts->color_write_mask >> ci) & 1u)) continue;
            const BOOL psoHas = ((psoColorMask >> ci) & 1u) && psoColorFmts && psoColorFmts[ci] != MTLPixelFormatInvalid;
            const BOOL passHas = ((passColorMask >> ci) & 1u) && passColorFmts && passColorFmts[ci] != MTLPixelFormatInvalid;
            if (!psoHas && passHas) {
                const char *pfName = gm_v5_pixel_format_serde_name(passColorFmts[ci]);
                if (pfName) { zIdx[nz] = ci; zNames[nz] = pfName; nz++; }
            } else if (psoHas && !passHas) {
                dIdx[nd++] = ci;
            }
        }
        if (nz > 0u) {
            rdna4x_v5_vj_key(&j, "zeroed_colors");
            rdna4x_v5_vj_appendf(&j, "{");
            for (size_t i = 0u; i < nz; ++i) {
                rdna4x_v5_vj_appendf(&j, "%s\"%u\":\"%s\"", i ? "," : "", zIdx[i], zNames[i]);
            }
            rdna4x_v5_vj_appendf(&j, "}");
            any = YES;
        }
        if (nd > 0u) {
            rdna4x_v5_vj_u32_set(&j, "dropped_colors", dIdx, nd);
            any = YES;
        }
    }
    if (depthClampActive && (facts->mask & RDNA4X_V5_FACT_DEPTH_CLAMP_RANGE)) {
        rdna4x_v5_vj_bool(&j, "depth_clamp_range", 1);
        any = YES;
    }
    if ((provokingFlags & 1u) && (facts->mask & RDNA4X_V5_FACT_ROTATED_WEIGHTS)) {
        rdna4x_v5_vj_bool(&j, "rotated_weights", 1);
        any = YES;
    }
    if ((provokingFlags & 2u) && (facts->mask & RDNA4X_V5_FACT_QUAD_PRIMITIVE_IDS)) {
        rdna4x_v5_vj_bool(&j, "quad_primitive_ids", 1);
        any = YES;
    }
    if ((provokingFlags & 4u) && (facts->mask & RDNA4X_V5_FACT_PRIVATE_LIST)) {
        rdna4x_v5_vj_bool(&j, "private_list", 1);
        any = YES;
    }
    if (regionViewports && (facts->mask & RDNA4X_V5_FACT_REGION_VIEWPORTS)) {
        rdna4x_v5_vj_bool(&j, "region_viewports", 1);
        any = YES;
    }
    if ((facts->mask & RDNA4X_V5_FACT_FUNCTION_TABLE_RANGE) &&
        RDNA4R.lim.maxStorageBufferRange > 0u &&
        facts->payload_bytes > RDNA4R.lim.maxStorageBufferRange) {
        rdna4x_v5_vj_bool(&j, "addressed_function_tables", 1);
        any = YES;
    }
    gm_v5_emit_collected_slots(&j, &c, &any);
    return gm_v5_finish_variant_json(&j, any);
}

GARNET_INTERNAL NSData *rdna4x_v5_build_tile_variant_json(const rdna4x_v5_runtime_facts_t *facts,
                                                         const gm_stage_slots_t *slots,
                                                         const RDNA4StageState *st,
                                                         id dev,
                                                         uint32_t passImageblockBytes) {
    if (!facts || facts->mask == 0ull || !rdna4x_v5_variants_enabled(garnet_getenv("GARNET_M2V_VARIANTS"))) {
        return nil;
    }
    GMV5SlotCollect c;
    gm_v5_collect_slot_facts(facts, NULL, NULL, slots, NULL, NULL, st, dev, &c);
    const BOOL needIb = ((facts->mask & RDNA4X_V5_FACT_IMAGEBLOCK_EXPLICIT) != 0ull) &&
                        facts->tile_imageblock_bytes > 0u &&
                        passImageblockBytes > 0u &&
                        passImageblockBytes < facts->tile_imageblock_bytes;

    rdna4x_v5_variant_json_t j;
    rdna4x_v5_vj_begin(&j);
    BOOL any = NO;
    if (needIb) {
        rdna4x_v5_vj_u32(&j, "kept_imageblock_bytes", passImageblockBytes);
        any = YES;
    }
    gm_v5_emit_collected_slots(&j, &c, &any);
    return gm_v5_finish_variant_json(&j, any);
}

/* ---- Dynamic-Library / Visible-Function Linkage Context ---- */
static void gm_extract_name_sha_arrays(NSArray<NSDictionary *> *items,
                                       const char ***namesOut, const char ***shasOut,
                                       size_t *countOut, NSMutableArray<NSString *> *keepAlive) {
    *namesOut = NULL;
    *shasOut = NULL;
    *countOut = 0u;
    if (!items.count) return;
    const char **names = (const char **)calloc(items.count, sizeof(const char *));
    const char **shas = (const char **)calloc(items.count, sizeof(const char *));
    if (!names || !shas) { free(names); free(shas); return; }
    size_t n = 0u;
    for (NSDictionary *d in items) {
        NSString *nm = [d[@"symbol"] isKindOfClass:NSString.class] ? d[@"symbol"] :
                       ([d[@"name"] isKindOfClass:NSString.class] ? d[@"name"] :
                        ([d[@"install_name"] isKindOfClass:NSString.class] ? d[@"install_name"] : nil));
        NSString *sh = [d[@"sha"] isKindOfClass:NSString.class] ? d[@"sha"] : nil;
        NSData *raw = [d[@"bytes"] isKindOfClass:NSData.class] ? d[@"bytes"] :
                      ([d[@"data"] isKindOfClass:NSData.class] ? d[@"data"] :
                       ([d[@"bc"] isKindOfClass:NSData.class] ? d[@"bc"] : nil));
        if (!sh.length && raw.length) {
            sh = rdna4_sha256hex(raw);
            if (sh) [keepAlive addObject:sh];
        }
        if (!nm.length) {
            nm = [NSString stringWithFormat:@"mod_%zu", n];
            [keepAlive addObject:nm];
        }
        if (nm.length && sh.length == 64u) {
            names[n] = nm.UTF8String;
            shas[n] = sh.UTF8String;
            n++;
        }
    }
    *namesOut = names;
    *shasOut = shas;
    *countOut = n;
}

static BOOL gm_extract_stage_input_descriptor(
    MTLStageInputOutputDescriptor *sd,
    rdna4x_v4_vertex_buffer_layout_t layouts[RDNA4X_V4_MAX_VERTEX_LAYOUTS],
    rdna4x_v4_vertex_attribute_t attrs[RDNA4X_V4_MAX_VERTEX_ATTRIBUTES],
    rdna4x_v4_vertex_descriptor_t *outDesc,
    BOOL *outHasStageInput,
    NSError **err) {
    if (outHasStageInput) *outHasStageInput = NO;
    if (outDesc) {
        memset(outDesc, 0, sizeof(*outDesc));
        outDesc->struct_size = (uint32_t)sizeof(*outDesc);
    }
    if (!sd || !outDesc) return YES;

    uint32_t usedBufMask = 0u;
    for (uint32_t i = 0u; i < RDNA4X_V4_MAX_VERTEX_ATTRIBUTES; ++i) {
        MTLAttributeDescriptor *ad = sd.attributes[i];
        if (!ad || ad.format == MTLAttributeFormatInvalid) continue;
        if (ad.format > UINT32_MAX || ad.offset > UINT32_MAX ||
            ad.bufferIndex >= RDNA4X_V4_MAX_VERTEX_LAYOUTS) {
            if (err) *err = rdna4_err(45, @"compute stageInputDescriptor attribute field exceeds ABI v4 range");
            return NO;
        }
        usedBufMask |= (1u << (uint32_t)ad.bufferIndex);
        attrs[outDesc->attribute_count++] = (rdna4x_v4_vertex_attribute_t){
            .attribute_index = i,
            .format = (uint32_t)ad.format,
            .offset = (uint32_t)ad.offset,
            .buffer_index = (uint32_t)ad.bufferIndex,
        };
    }

    int hasIndexedLayout = 0;
    for (uint32_t i = 0u; i < RDNA4X_V4_MAX_VERTEX_LAYOUTS; ++i) {
        MTLBufferLayoutDescriptor *ld = sd.layouts[i];
        if (!ld) continue;
        const BOOL needed = ((usedBufMask >> i) & 1u) != 0u;
        if (!needed && ld.stride == 0u && ld.stepFunction == MTLStepFunctionPerVertex && ld.stepRate == 1u) {
            continue;
        }
        if (ld.stepFunction > UINT32_MAX || ld.stepRate > UINT32_MAX) {
            if (err) *err = rdna4_err(45, @"compute stageInputDescriptor layout step exceeds ABI v4 range");
            return NO;
        }
        uint32_t stride = 0u;
        if (ld.stride == MTLBufferLayoutStrideDynamic) {
            stride = RDNA4X_V4_STRIDE_DYNAMIC;
        } else if (ld.stride >= RDNA4X_V4_STRIDE_DYNAMIC) {
            if (err) *err = rdna4_err(45, @"compute stageInputDescriptor layout stride exceeds ABI v4 range");
            return NO;
        } else {
            stride = (uint32_t)ld.stride;
        }
        if (rdna4x_v4_stage_input_is_indexed_step((uint32_t)ld.stepFunction)) {
            hasIndexedLayout = 1;
        }
        layouts[outDesc->layout_count++] = (rdna4x_v4_vertex_buffer_layout_t){
            .buffer_index = i,
            .stride = stride,
            .step_function = (uint32_t)ld.stepFunction,
            .step_rate = (uint32_t)ld.stepRate,
        };
    }

    if (outDesc->layout_count == 0u && outDesc->attribute_count == 0u) {
        return YES;
    }

    uint32_t packedIndex = 0u;
    if (sd.indexType > UINT32_MAX || sd.indexBufferIndex > UINT32_MAX ||
        rdna4x_v4_stage_input_pack_index((uint32_t)sd.indexType, (uint32_t)sd.indexBufferIndex,
                                         hasIndexedLayout, &packedIndex) != 0) {
        if (err) *err = rdna4_err(45, @"compute stageInputDescriptor index type or index buffer out of range");
        return NO;
    }
    outDesc->reserved = packedIndex;
    if (outDesc->layout_count) outDesc->layouts = layouts;
    if (outDesc->attribute_count) outDesc->attributes = attrs;
    if (outHasStageInput) *outHasStageInput = YES;
    return YES;
}

static void gm_link_ctx_set_stage_input(
    RDNA4LinkCtx *ctx,
    const rdna4x_v4_vertex_descriptor_t *vd,
    const rdna4x_v4_vertex_buffer_layout_t layouts[RDNA4X_V4_MAX_VERTEX_LAYOUTS],
    const rdna4x_v4_vertex_attribute_t attrs[RDNA4X_V4_MAX_VERTEX_ATTRIBUTES]) {
    if (!ctx || !vd) return;
    ctx->hasStageInput = YES;
    ctx->stageInputLayoutCount = vd->layout_count;
    ctx->stageInputAttrCount = vd->attribute_count;
    ctx->stageInputReserved = vd->reserved;
    if (vd->layout_count > 0u) {
        memcpy(ctx->stageInputLayouts, layouts, vd->layout_count * sizeof(*layouts));
    }
    if (vd->attribute_count > 0u) {
        memcpy(ctx->stageInputAttrs, attrs, vd->attribute_count * sizeof(*attrs));
    }
}

static RDNA4LinkCtx *gm_build_linkage_ctx(id desc, id<MTLFunction> fn,
                                          const char *linkedProp,
                                          const char *preloadProp,
                                          uint32_t stageSlot,
                                          NSError **why) {
    if (!fn) return nil;
    id lf = desc ? rdna4x_prop(desc, linkedProp) : nil;
    id preloaded = desc ? rdna4x_prop(desc, preloadProp) : nil;
    BOOL f = lf ? rdna4x_array_nonempty(lf, "functions") : NO;
    BOOL bf = lf ? rdna4x_array_nonempty(lf, "binaryFunctions") : NO;
    BOOL pf = lf ? rdna4x_array_nonempty(lf, "privateFunctions") : NO;
    id groupsObj = lf ? rdna4x_prop(lf, "groups") : nil;
    BOOL gg = ([groupsObj isKindOfClass:NSDictionary.class] && [(NSDictionary *)groupsObj count] > 0);
    BOOL pl = preloaded ? rdna4x_array_nonempty(preloaded, NULL) : NO;
    BOOL addBin = desc &&
        ((stageSlot == 0u && rdna4x_bool_prop(desc, "supportAddingVertexBinaryFunctions")) ||
         (stageSlot == 1u && rdna4x_bool_prop(desc, "supportAddingFragmentBinaryFunctions")) ||
         (stageSlot == 2u && rdna4x_bool_prop(desc, "supportAddingBinaryFunctions")));
    const BOOL openCLMode = (stageSlot == 2u && desc) ? rdna4x_bool_prop(desc, "openCLModeEnabled") : NO;

    rdna4x_v4_vertex_buffer_layout_t stageLayouts[RDNA4X_V4_MAX_VERTEX_LAYOUTS];
    rdna4x_v4_vertex_attribute_t stageAttrs[RDNA4X_V4_MAX_VERTEX_ATTRIBUTES];
    rdna4x_v4_vertex_descriptor_t stageVdesc;
    memset(&stageVdesc, 0, sizeof(stageVdesc));
    BOOL hasStageInput = NO;
    if (stageSlot == 2u && desc) {
        id rawStageIn = rdna4x_prop(desc, "stageInputDescriptor");
        if ([rawStageIn isKindOfClass:MTLStageInputOutputDescriptor.class]) {
            NSError *stageInErr = nil;
            if (!gm_extract_stage_input_descriptor((MTLStageInputOutputDescriptor *)rawStageIn,
                                                   stageLayouts, stageAttrs, &stageVdesc,
                                                   &hasStageInput, &stageInErr)) {
                RDNA4LinkCtx *ctx = [RDNA4LinkCtx new];
                ctx->fn = fn;
                ctx->deps = @[];
                ctx->dynlibs = @[];
                ctx->visibleFns = @[];
                ctx->intersectionFns = @[];
                ctx->openCLMode = openCLMode;
                ctx->lsha = @"";
                ctx->linkageError = stageInErr ?: rdna4_err(45, @"invalid compute stageInputDescriptor");
                if (why) *why = ctx->linkageError;
                return ctx;
            }
        }
    }

    if (!(f || bf || pf || gg || pl || addBin)) {
        if (!openCLMode && !hasStageInput) return nil;
        RDNA4LinkCtx *ctx = [RDNA4LinkCtx new];
        ctx->fn = fn;
        ctx->deps = @[];
        ctx->dynlibs = @[];
        ctx->visibleFns = @[];
        ctx->intersectionFns = @[];
        ctx->openCLMode = openCLMode;
        NSString *baseSha = rdna4_fn_sha_with_opts(fn, openCLMode ? RDNA4X_V4_OPT_OPENCL_MODE : 0u);
        if (hasStageInput) {
            gm_link_ctx_set_stage_input(ctx, &stageVdesc, stageLayouts, stageAttrs);
            char stageSha[65] = { 0 };
            if (baseSha.length == 64u &&
                rdna4x_v4_stage_cache_sha_with_vdesc(stageSha, baseSha.UTF8String, &stageVdesc) == 0) {
                ctx->lsha = [NSString stringWithUTF8String:stageSha];
            } else {
                ctx->lsha = @"";
                ctx->linkageError = rdna4_err(45, @"failed to compute stageInputDescriptor cache key");
                if (why) *why = ctx->linkageError;
            }
        } else {
            ctx->lsha = baseSha;
        }
        return ctx;
    }

    NSArray<NSDictionary *> *deps = nil;
    NSArray<NSDictionary *> *visFns = nil;
    NSArray<NSDictionary *> *iftFns = nil;
    NSArray<NSDictionary *> *dynlibs = nil;
    NSString *collectWhy = nil;
    BOOL collected = gm_rt_link_collect(lf, preloaded, &deps, &visFns, &iftFns, &dynlibs, &collectWhy);
    if (!collected) {
        if (why) *why = rdna4_err(45, collectWhy ?: @"failed collecting linked functions");
        RDNA4LinkCtx *ctx = nil;
        if (!ctx && why && fn && (f || bf || pf || gg || pl || addBin) && rdna4x_active()) {
            ctx = [RDNA4LinkCtx new];
            ctx->fn = fn;
            ctx->lsha = @"0000000000000000000000000000000000000000000000000000000000000000";
            ctx->useStage2 = YES;
            ctx->requireStage2 = YES;
            ctx->openCLMode = openCLMode;
            ctx->linkageError = *why;
        }
        return ctx;
    }

    const BOOL useStage3 = (iftFns.count > 0u);
    const BOOL useStage2 = (useStage3 || dynlibs.count > 0u || visFns.count > 0u || bf || pl || addBin);
    const BOOL requireStage2 = (dynlibs.count > 0 || visFns.count > 0 || deps.count > 0 || f || bf || pf || gg || pl || addBin);
    RDNA4LinkCtx *ctx = [RDNA4LinkCtx new];
    ctx->fn = fn;
    ctx->deps = deps ?: @[];
    ctx->dynlibs = dynlibs ?: @[];
    ctx->visibleFns = visFns ?: @[];
    ctx->intersectionFns = iftFns ?: @[];
    ctx->requireStage2 = requireStage2;
    ctx->useStage2 = useStage2;
    ctx->useStage3 = useStage3;
    ctx->openCLMode = openCLMode;

    NSString *baseSha = rdna4_fn_sha_with_opts(fn, openCLMode ? RDNA4X_V4_OPT_OPENCL_MODE : 0u);
    if (requireStage2 && baseSha.length == 64u) {
        NSMutableArray<NSString *> *keepAlive = [NSMutableArray array];
        const char **depNames = NULL, **depShas = NULL; size_t nd = 0u;
        const char **dlNames = NULL, **dlShas = NULL; size_t nl = 0u;
        const char **visNames = NULL, **visShas = NULL; size_t nv = 0u;
        const char **iftNames = NULL, **iftShas = NULL; size_t ni = 0u;
        gm_extract_name_sha_arrays(ctx->deps, &depNames, &depShas, &nd, keepAlive);
        gm_extract_name_sha_arrays(ctx->dynlibs, &dlNames, &dlShas, &nl, keepAlive);
        gm_extract_name_sha_arrays(ctx->visibleFns, &visNames, &visShas, &nv, keepAlive);
        gm_extract_name_sha_arrays(ctx->intersectionFns, &iftNames, &iftShas, &ni, keepAlive);

        char linkSha[65] = { 0 };
        int krc = useStage3
            ? gm_rt_ift_link_sha(linkSha, baseSha.UTF8String,
                                 nd, depNames, depShas,
                                 nl, dlNames, dlShas,
                                 nv, visNames, visShas,
                                 ni, iftNames, iftShas)
            : rdna4dl_stage2_link_sha(linkSha, baseSha.UTF8String,
                                      nd, depNames, depShas,
                                      nl, dlNames, dlShas,
                                      nv, visNames, visShas);
        if (krc == 0) {
            ctx->lsha = [NSString stringWithUTF8String:linkSha];
        } else {
            ctx->lsha = baseSha;
        }
        free(depNames); free(depShas);
        free(dlNames); free(dlShas);
        free(visNames); free(visShas);
        free(iftNames); free(iftShas);
    } else {
        ctx->lsha = baseSha;
    }

    if (hasStageInput) {
        gm_link_ctx_set_stage_input(ctx, &stageVdesc, stageLayouts, stageAttrs);
        char stageSha[65] = { 0 };
        if (ctx->lsha.length == 64u &&
            rdna4x_v4_stage_cache_sha_with_vdesc(stageSha, ctx->lsha.UTF8String, &stageVdesc) == 0) {
            ctx->lsha = [NSString stringWithUTF8String:stageSha];
        } else {
            ctx->lsha = @"";
            ctx->linkageError = rdna4_err(45, @"failed to compute stageInputDescriptor cache key");
            if (why) *why = ctx->linkageError;
        }
    }

    return ctx;
}

GARNET_INTERNAL void rdna4x_linkage_compute(id desc) {
    if (!desc) return;
    id<MTLFunction> fn = rdna4x_prop(desc, "computeFunction");
    if (!fn) return;
    NSError *err = nil;
    RDNA4LinkCtx *ctx = gm_build_linkage_ctx(desc, fn, "linkedFunctions", "preloadedLibraries", 2u, &err);
    if (ctx && err && !ctx->linkageError) ctx->linkageError = err;
    rdna4_lk_install(2u, ctx);
}

GARNET_INTERNAL void rdna4x_linkage_render(id desc) {
    if (!desc) return;
    id<MTLFunction> vs = rdna4x_prop(desc, "vertexFunction");
    id<MTLFunction> fs = rdna4x_prop(desc, "fragmentFunction");
    if (vs) {
        NSError *ve = nil;
        RDNA4LinkCtx *vctx = gm_build_linkage_ctx(desc, vs, "vertexLinkedFunctions", "vertexPreloadedLibraries", 0u, &ve);
        if (vctx && ve && !vctx->linkageError) vctx->linkageError = ve;
        rdna4_lk_install(0u, vctx);
    }
    if (fs) {
        NSError *fe = nil;
        RDNA4LinkCtx *fctx = gm_build_linkage_ctx(desc, fs, "fragmentLinkedFunctions", "fragmentPreloadedLibraries", 1u, &fe);
        if (fctx && fe && !fctx->linkageError) fctx->linkageError = fe;
        rdna4_lk_install(1u, fctx);
    }
}

/* Thread-local Stage-2 linkage context slots (0=vert, 1=frag, 2=compute), retained until cleared by RDNA4_LK_SCOPE. */
static __thread CFTypeRef g_tlsLinkCtx[4] = { NULL, NULL, NULL, NULL };

GARNET_INTERNAL void rdna4_lk_install(uint32_t stage, RDNA4LinkCtx *ctx) {
    if (stage >= 4u) return;
    CFTypeRef retained = ctx ? CFBridgingRetain(ctx) : NULL;
    CFTypeRef old = g_tlsLinkCtx[stage];
    g_tlsLinkCtx[stage] = retained;
    if (old) CFRelease(old);
}

GARNET_INTERNAL RDNA4LinkCtx *rdna4_lk_for(id<MTLFunction> fn) {
    if (!fn) return nil;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (!g_tlsLinkCtx[i]) continue;
        RDNA4LinkCtx *c = (__bridge RDNA4LinkCtx *)g_tlsLinkCtx[i];
        if (c && c->fn == fn) return c;
    }
    return nil;
}

GARNET_INTERNAL NSError *rdna4_lk_error(id<MTLFunction> fn) {
    RDNA4LinkCtx *c = rdna4_lk_for(fn);
    return c ? c->linkageError : nil;
}

GARNET_INTERNAL NSData *rdna4_function_reflection_data(id<MTLFunction> fn) {
    if (!fn) return nil;
    id d = rdna4x_prop(fn, "reflectionData");
    if ([d isKindOfClass:NSData.class] && ((NSData *)d).length > 0u) return (NSData *)d;
    return nil;
}
