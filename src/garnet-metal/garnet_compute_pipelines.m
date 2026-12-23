// garnet_compute_pipelines.m - GarnetMetal modular compilation unit.
#if !defined(GARNET_INTERNAL) && !defined(GARNET_METAL_MODULAR_BUILD)
#define GARNET_INTERNAL static
#endif
#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif
#import <os/lock.h>
#include "garnet_arguments_internal.h"
#include "garnet_shaders_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_buffer_registry.h"
#include "garnet_pipelines_internal.h"
#include "garnet_luma_workgroup.h"
#include "garnet_indirect_compute.h"
#include "garnet_tensor_pure.h"
#include "garnet_tensor_matrix_pure.h"
#include "core/gm_shader_cache.h"
#include "core/gm_dispatch_split.h"

// ---------------------------------------------------------------------------------------------------------------
// RDNA4ComputePipelineState (11e R2): SPIR-V + meta sidecar from spvcache; ThreadsDynamic modules take the local size as spec ids 0..2.
// ---------------------------------------------------------------------------------------------------------------

static _Atomic uint64_t rdna4_icb_compute_pso_seq;
// Serialize heavy (>= 1 MiB SPIR-V) vkCreateComputePipelines calls so concurrent
// shader compile threads (e.g. Blender Cycles) do not multiply peak RADV/ACO RAM
// on 16 GiB systems. Strictly a leaf lock (order: PSO._lock -> rdna4_heavy_compute_pipe_mu);
// NEVER acquires any PSO _lock or other GarnetMetal mutex while held.
#define RDNA4_HEAVY_COMPUTE_SPV_BYTES (1u << 20)
static pthread_mutex_t rdna4_heavy_compute_pipe_mu = PTHREAD_MUTEX_INITIALIZER;

static VkResult rdna4_create_compute_pipeline_guarded(
    VkDevice dev, VkPipelineCache pc, const VkComputePipelineCreateInfo *ci,
    size_t spvBytes, VkPipeline *out) {
    const BOOL serialize = (spvBytes >= RDNA4_HEAVY_COMPUTE_SPV_BYTES);
    if (serialize) pthread_mutex_lock(&rdna4_heavy_compute_pipe_mu);
    VkResult r = vkCreateComputePipelines(dev, pc, 1, ci, NULL, out);
    if (serialize) pthread_mutex_unlock(&rdna4_heavy_compute_pipe_mu);
    return r;
}

static pthread_mutex_t rdna4_icb_compute_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static NSHashTable *rdna4_icb_compute_reg;

GARNET_INTERNAL_EXTERN void gm_v4_desc_buf_layout_forget(VkDescriptorSetLayout dsl);

#define RDNA4_COMP_PSO_CACHE_CAP 512u
typedef struct {
    char sha[65];
    char label[128];
    uint8_t hasLabel;
    uint8_t openCLMode;
    NSUInteger maxThreads;
    const void *devPtr;
    CFTypeRef pso;   // retained (+1) via CFBridgingRetain; released outside lock via CFBridgingRelease
    uint64_t lru;
} RDNA4CompPSOCacheSlot;
static os_unfair_lock rdna4_comp_pso_cache_lock = OS_UNFAIR_LOCK_INIT;
static RDNA4CompPSOCacheSlot rdna4_comp_pso_cache[RDNA4_COMP_PSO_CACHE_CAP];
static uint64_t rdna4_comp_pso_cache_seq;

#define GM_COMPUTE_PSO_FAST_SLOTS 4u
typedef struct {
    uint32_t          local[3];
    uint32_t          tg0;
    uint32_t          tg_count;
    uint8_t           multi_region;
    uint64_t          sparse_lo;
    uint64_t          sparse_hi;
    _Atomic uintptr_t pipe;
} gm_local_pso_fast_slot_t;

typedef struct {
    gm_local_pso_fast_slot_t slots[GM_COMPUTE_PSO_FAST_SLOTS];
    uint32_t                 count; /* Guarded by _lock on write; slots are write-once with release/acquire. */
} gm_local_pso_fast_t;

@interface RDNA4ComputePipelineState () {
    gm_local_pso_fast_t _v4FastCache;
    gm_local_pso_fast_t _ptgFastCache;
    VkShaderModule _storageAlphaModule;
    uint8_t _spvSha[32];
    BOOL _hasSpvSha;
    uint64_t _v4LayoutHash;
    NSMutableArray<NSValue *> *_ownedVariants;
    NSMutableArray<NSValue *> *_sharedPipeEntries;
}
@end

static pthread_once_t g_noCompPsoCacheOnce = PTHREAD_ONCE_INIT;
static BOOL           g_noCompPsoCache = NO;
static void rdna4_init_comp_pso_cache_env(void) {
    const char *env = getenv("GARNET_NO_COMP_PSO_CACHE");
    g_noCompPsoCache = (env && env[0] == '1' && env[1] == '\0') ? YES : NO;
}
static BOOL rdna4_comp_pso_cache_disabled(void) {
    pthread_once(&g_noCompPsoCacheOnce, rdna4_init_comp_pso_cache_env);
    return g_noCompPsoCache;
}

static BOOL rdna4_comp_pso_label_key(NSString *label, char out[128], uint8_t *hasLabel) {
    out[0] = '\0';
    *hasLabel = 0u;
    if (!label) return YES;
    const char *utf8 = label.UTF8String;
    if (!utf8) return NO;
    const size_t n = strlen(utf8);
    if (n >= 128u) return NO;
    memcpy(out, utf8, n + 1u);
    *hasLabel = 1u;
    return YES;
}

GARNET_INTERNAL RDNA4ComputePipelineState *rdna4_compute_pso_cache_get_keyed_ex(
    id dev, id fn, NSString *label, NSUInteger maxThreads, BOOL openCLMode) {
    if (!dev || !fn || rdna4_comp_pso_cache_disabled()) return nil;
    char lblKey[128];
    uint8_t hasLbl = 0u;
    if (!rdna4_comp_pso_label_key(label, lblKey, &hasLbl)) return nil;
    const uint8_t oclFlag = openCLMode ? 1u : 0u;
    NSString *sha = rdna4_fn_sha_with_opts(fn, openCLMode ? RDNA4X_V4_OPT_OPENCL_MODE : 0u);
    if (!sha || sha.length != 64u) return nil;
    const char *key = sha.UTF8String;
    if (!key) return nil;
    const NSUInteger devMax = rdna4_device_caps().invocations;
    const NSUInteger effMax = (maxThreads > 0u && maxThreads < devMax) ? maxThreads : devMax;
    const void *devPtr = (__bridge const void *)dev;
    RDNA4ComputePipelineState *hit = nil;
    os_unfair_lock_lock(&rdna4_comp_pso_cache_lock);
    for (uint32_t i = 0; i < RDNA4_COMP_PSO_CACHE_CAP; i++) {
        RDNA4CompPSOCacheSlot *s = &rdna4_comp_pso_cache[i];
        if (!s->pso || s->devPtr != devPtr || s->hasLabel != hasLbl ||
            s->openCLMode != oclFlag || s->maxThreads != effMax) continue;
        if (hasLbl && strcmp(s->label, lblKey) != 0) continue;
        RDNA4ComputePipelineState *cand = (__bridge RDNA4ComputePipelineState *)s->pso;
        if (memcmp(s->sha, key, 64u) == 0 && [cand device] == dev) {
            s->lru = ++rdna4_comp_pso_cache_seq;
            hit = cand;
            break;
        }
    }
    os_unfair_lock_unlock(&rdna4_comp_pso_cache_lock);
    return hit;
}

GARNET_INTERNAL void rdna4_compute_pso_cache_put_keyed_ex(
    id dev, id fn, NSString *label, NSUInteger maxThreads, BOOL openCLMode, RDNA4ComputePipelineState *pso) {
    if (!dev || !fn || !pso || ![pso rdna4IsCacheable] || rdna4_comp_pso_cache_disabled()) return;
    char lblKey[128];
    uint8_t hasLbl = 0u;
    if (!rdna4_comp_pso_label_key(label, lblKey, &hasLbl)) return;
    const uint8_t oclFlag = openCLMode ? 1u : 0u;
    NSString *sha = rdna4_fn_sha_with_opts(fn, openCLMode ? RDNA4X_V4_OPT_OPENCL_MODE : 0u);
    if (!sha || sha.length != 64u) return;
    const char *key = sha.UTF8String;
    if (!key) return;
    const NSUInteger devMax = rdna4_device_caps().invocations;
    const NSUInteger effMax = (maxThreads > 0u && maxThreads < devMax) ? maxThreads : devMax;
    const void *devPtr = (__bridge const void *)dev;
    CFTypeRef retained = CFBridgingRetain(pso);
    CFTypeRef evicted = NULL;
    os_unfair_lock_lock(&rdna4_comp_pso_cache_lock);
    uint32_t victim = 0u;
    uint64_t bestLru = UINT64_MAX;
    for (uint32_t i = 0; i < RDNA4_COMP_PSO_CACHE_CAP; i++) {
        RDNA4CompPSOCacheSlot *s = &rdna4_comp_pso_cache[i];
        if (!s->pso) { victim = i; break; }
        RDNA4ComputePipelineState *cand = (__bridge RDNA4ComputePipelineState *)s->pso;
        if (s->devPtr == devPtr && s->hasLabel == hasLbl && s->openCLMode == oclFlag &&
            s->maxThreads == effMax && (!hasLbl || strcmp(s->label, lblKey) == 0) &&
            memcmp(s->sha, key, 64u) == 0 && [cand device] == dev) {
            victim = i;
            break;
        }
        if (s->lru < bestLru) { bestLru = s->lru; victim = i; }
    }
    RDNA4CompPSOCacheSlot *slot = &rdna4_comp_pso_cache[victim];
    evicted = slot->pso;
    memcpy(slot->sha, key, 64u);
    slot->sha[64] = '\0';
    memcpy(slot->label, lblKey, sizeof slot->label);
    slot->hasLabel = hasLbl;
    slot->openCLMode = oclFlag;
    slot->maxThreads = effMax;
    slot->devPtr = devPtr;
    slot->pso = retained;
    slot->lru = ++rdna4_comp_pso_cache_seq;
    os_unfair_lock_unlock(&rdna4_comp_pso_cache_lock);
    if (evicted) (void)CFBridgingRelease(evicted);
}

GARNET_INTERNAL RDNA4ComputePipelineState *rdna4_compute_pso_cache_get_keyed(
    id dev, id fn, NSString *label, NSUInteger maxThreads) {
    return rdna4_compute_pso_cache_get_keyed_ex(dev, fn, label, maxThreads, NO);
}

GARNET_INTERNAL void rdna4_compute_pso_cache_put_keyed(
    id dev, id fn, NSString *label, NSUInteger maxThreads, RDNA4ComputePipelineState *pso) {
    rdna4_compute_pso_cache_put_keyed_ex(dev, fn, label, maxThreads, NO, pso);
}

GARNET_INTERNAL RDNA4ComputePipelineState *rdna4_compute_pso_cache_get_labeled(id dev, id fn, NSString *label) {
    return rdna4_compute_pso_cache_get_keyed(dev, fn, label, 0u);
}

GARNET_INTERNAL void rdna4_compute_pso_cache_put_labeled(id dev, id fn, NSString *label, RDNA4ComputePipelineState *pso) {
    NSUInteger maxThreads = pso ? [(id<MTLComputePipelineState>)pso maxTotalThreadsPerThreadgroup] : 0u;
    rdna4_compute_pso_cache_put_keyed(dev, fn, label, maxThreads, pso);
}

GARNET_INTERNAL RDNA4ComputePipelineState *rdna4_compute_pso_cache_get(id dev, id fn) {
    return rdna4_compute_pso_cache_get_labeled(dev, fn, nil);
}

GARNET_INTERNAL void rdna4_compute_pso_cache_put(id dev, id fn, RDNA4ComputePipelineState *pso) {
    rdna4_compute_pso_cache_put_labeled(dev, fn, [pso label], pso);
}

static void rdna4_icb_compute_reg_add(id pso) {
    if (!pso) return;
    pthread_mutex_lock(&rdna4_icb_compute_reg_mu);
    if (!rdna4_icb_compute_reg) rdna4_icb_compute_reg = [NSHashTable weakObjectsHashTable];
    [rdna4_icb_compute_reg addObject:pso];
    pthread_mutex_unlock(&rdna4_icb_compute_reg_mu);
}

GARNET_INTERNAL NSArray *rdna4_icb_compute_reg_for_device(id dev) {
    if (!dev) return @[];
    NSMutableArray *out = [NSMutableArray array];
    pthread_mutex_lock(&rdna4_icb_compute_reg_mu);
    for (id obj in rdna4_icb_compute_reg) {
        if ([obj device] == dev && [(id<MTLComputePipelineState>)obj supportIndirectCommandBuffers]) {
            [out addObject:obj];
            if (out.count >= RDNA4_ICB_MAX_CANDIDATE_PIPELINES) break;
        }
    }
    pthread_mutex_unlock(&rdna4_icb_compute_reg_mu);
    return out;
}


#include "garnet_rt_triangle_pipeline.h"
#include "garnet_rt_triangle_spv.h"

@implementation RDNA4ComputePipelineState {
    BOOL _wmmaFastPath;
    uint32_t _tmSlot[3];
    NSUInteger _tmType[3];
    BOOL _tmWrite[3];
    uint32_t _tmCount;
    NSUInteger _maxThreadsPerThreadgroup;
}
- (instancetype)initPlaceholderWithDevice:(id)device function:(id)fn {
    if (!(self = [super init])) return nil;
    _dev = device;
    _noop = YES;
    _lock = [NSLock new];
    _owned = [NSMutableArray array];
    _variants = [NSMutableDictionary dictionary];
    _pm4Variants = [NSMutableDictionary dictionary];
    _icbVariants = [NSMutableDictionary dictionary];
    _maxThreadsPerThreadgroup = rdna4_device_caps().invocations;
    NSString *sha = rdna4_fn_sha(fn);
    if (sha.length == 64u) {
        _hsFn = fn;
        _hsLk = rdna4_lk_for(fn);
        NSString *fnLabel = [fn respondsToSelector:@selector(name)] ? [fn name] : @"?";
        rdna4hs_register(self, @[ sha ], YES, [@"kernel " stringByAppendingString:fnLabel ?: @"?"],
                         ^BOOL(id target) { return [(RDNA4ComputePipelineState *)target rdna4HotRebuild]; });
    }
    return self;
}
- (RDNA4ComputePipelineState *)rdna4Real {
    uintptr_t ptr = rdna4hs_load(&_realp);
    return ptr ? (__bridge RDNA4ComputePipelineState *)(void *)ptr : nil;
}
- (BOOL)rdna4HotRebuild {
    if (!_hsFn) return NO;
    NSError *buildErr = nil;
    RDNA4_LK_SCOPE;
    if (_hsLk) rdna4_lk_install(2, _hsLk);
    RDNA4ComputePipelineState *rebuilt = [[RDNA4ComputePipelineState alloc] initWithDevice:_dev function:_hsFn error:&buildErr];
    if (!rebuilt) {
        RDNA4LOG_ERR("hot-swap compute rebuild failed: %s", buildErr.localizedDescription.UTF8String);
        return NO;
    }
    rebuilt->_lbl = _lbl;
    rebuilt->_icb = _icb;
    rebuilt->_icbToken = _icbToken;
    rebuilt->_icbFn = _icbFn;
    rebuilt->_icbLk = _icbLk;
    rebuilt->_maxThreadsPerThreadgroup = _maxThreadsPerThreadgroup;
    if (rebuilt->_icb) rdna4_icb_compute_reg_add(rebuilt);
    uintptr_t retained = (uintptr_t)CFBridgingRetain(rebuilt);
    if (!rdna4hs_install(&_realp, retained)) {
        CFRelease((CFTypeRef)retained);
        return NO;
    }
    return YES;
}
- (void)rdna4EnableICBForDescriptor:(MTLComputePipelineDescriptor *)descriptor {
    if (!descriptor || ![descriptor respondsToSelector:@selector(supportIndirectCommandBuffers)] ||
        !descriptor.supportIndirectCommandBuffers)
        return;
    _icb = YES;
    if (!_icbFn) _icbFn = descriptor.computeFunction;
    if (!_icbToken) {
        uint64_t seq = (atomic_fetch_add(&rdna4_icb_compute_pso_seq, 1) % UINT64_C(0x7FFFFFFF)) + 1ull;
        _icbToken = RDNA4_ICB_PSO_TOKEN_TAG | RDNA4_ICB_COMPUTE_PSO_BIT | seq;
    }
    if (!_icbVariants) _icbVariants = [NSMutableDictionary dictionary];
    rdna4_icb_compute_reg_add(self);
}
- (BOOL)noop { return _noop; }
- (BOOL)rdna4IsCacheable {
    return !_noop && !_icb &&
           !_vft.present && !_rt.ift.table_count && !_rt.ift.handle_count &&
           !_tracePipeline;
}
- (BOOL)rdna4LumaWorkgroup { return _lumaWorkgroup; }
- (const RDNA4WorkgroupSpec *)rdna4WorkgroupSpec { return &_wgSpec; }
- (instancetype)initWithDevice:(id)dev function:(id)fn error:(NSError **)err {
    NSString *fname = nil; NSData *metaData = nil; NSError *e = nil;
    NSData *spv = rdna4_spv_lookup_raw(fn, "kernel", 0u, &e, &fname, &metaData, NULL);
    if (!spv) { if (err) *err = e; return nil; }
    return [self initWithDevice:dev function:fn spv:spv metaData:metaData meta:nil fname:fname error:err];
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLComputePipelineDescriptor *)descriptor options:(NSUInteger)options error:(NSError **)err {
    if (!descriptor || !descriptor.computeFunction) {
        if (err) *err = rdna4_err(61, @"compute pipeline descriptor has no computeFunction");
        return nil;
    }
    id fn = descriptor.computeFunction;
    BOOL installedLk = NO;
    if (rdna4_lk_for(fn) == nil) {
        rdna4x_linkage_compute(descriptor);
        installedLk = (rdna4_lk_for(fn) != nil);
    }
    NSError *lkErr = rdna4_lk_error(fn);
    if (lkErr) {
        if (installedLk) rdna4_lk_install(2, nil);
        if (err) *err = lkErr;
        return nil;
    }
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
    NSData *baSpv = nil, *baVk = nil;
    NSDictionary *baMeta = nil;
    rdna4ba_fingerprint_t baFp = {0};
    BOOL baHit = NO;
    NSError *baErr = nil;
    if (!rdna4_ba_lookup_compute(dev, descriptor, options, &baSpv, &baMeta, &baVk, &baFp, &baHit, &baErr)) {
        if (installedLk) rdna4_lk_install(2, nil);
        if (err) *err = baErr;
        return nil;
    }
    if (baHit) {
        if (!rdna4_radv_open(err)) {
            if (installedLk) rdna4_lk_install(2, nil);
            return nil;
        }
        NSString *fname = [fn respondsToSelector:@selector(name)] ? [fn name] : @"?";
        rdna4_ba_vkcache_scope_t vcScope;
        rdna4_ba_vkcache_scope_begin(&vcScope, baVk, &baFp);
        self = [self initWithDevice:dev function:fn spv:baSpv meta:baMeta fname:fname error:err];
        rdna4_ba_vkcache_scope_end(&vcScope);
        RDNA4LinkCtx *icbLk = rdna4_lk_for(fn);
        if (installedLk) rdna4_lk_install(2, nil);
        if (self) {
            if (descriptor.label) _lbl = [descriptor.label copy];
            _compDesc = [descriptor copy];
            NSUInteger devMax = rdna4_device_caps().invocations;
            NSUInteger reqMax = descriptor.maxTotalThreadsPerThreadgroup;
            _maxThreadsPerThreadgroup = (reqMax > 0u && reqMax < devMax) ? reqMax : devMax;
            [self rdna4EnableICBForDescriptor:descriptor];
            if (_icb && !_icbLk) _icbLk = icbLk;
        }
        return self;
    }
#else
    if (options & ((NSUInteger)1u << 2)) {
        if (installedLk) rdna4_lk_install(2, nil);
        if (err) *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
            code:(NSInteger)MTLBinaryArchiveErrorCompilationFailure
            userInfo:@{ NSLocalizedDescriptionKey: @"Compute pipeline missed binary archive (MTLPipelineOptionFailOnBinaryArchiveMiss)" }];
        return nil;
    }
#endif
    self = [self initWithDevice:dev function:fn error:err];
    RDNA4LinkCtx *icbLk = rdna4_lk_for(fn);
    if (installedLk) rdna4_lk_install(2, nil);
    if (self) {
        if (descriptor.label) _lbl = [descriptor.label copy];
        _compDesc = [descriptor copy];
        NSUInteger devMax = rdna4_device_caps().invocations;
        NSUInteger reqMax = descriptor.maxTotalThreadsPerThreadgroup;
        _maxThreadsPerThreadgroup = (reqMax > 0u && reqMax < devMax) ? reqMax : devMax;
        [self rdna4EnableICBForDescriptor:descriptor];
        if (_icb && !_icbLk) _icbLk = icbLk;
    }
    return self;
}

- (instancetype)initWithDevice:(id)dev tileDescriptor:(id)d options:(NSUInteger)options error:(NSError **)err {
    (void)options;
    id tileFn = rdna4x_prop(d, "tileFunction");
    if (!d || !tileFn) {
        if (err) *err = rdna4_err(61, @"tile pipeline descriptor missing tileFunction");
        return nil;
    }
    NSData *spv = nil, *metaData = nil;
    RDNA4LinkCtx *lk = rdna4_lk_for(tileFn);
    if (!rdna4x_v5_translate_tile_pipeline(d, tileFn, lk, nil, &spv, &metaData, err)) {
        return nil;
    }
    NSString *fname = [tileFn respondsToSelector:@selector(name)] ? [tileFn name] : @"tile";
    id lblObj = rdna4x_prop(d, "label");
    NSString *lbl = [lblObj isKindOfClass:[NSString class]] ? (NSString *)lblObj : fname;
    self = [self initWithDevice:dev function:tileFn spv:spv metaData:metaData meta:nil fname:lbl error:err];
    if (!self) return nil;
    _isTile = YES;
    _compDesc = [d respondsToSelector:@selector(copyWithZone:)] ? [d copy] : d;
    id smpObj = rdna4x_prop(d, "rasterSampleCount");
    _tileSampleCount = ([smpObj respondsToSelector:@selector(unsignedIntValue)] && [smpObj unsignedIntValue] > 0u)
        ? [smpObj unsignedIntValue] : 1u;
    id colorAtts = rdna4x_prop(d, "colorAttachments");
    for (uint32_t i = 0u; i < 8u; ++i) {
        id ca = (colorAtts && [colorAtts respondsToSelector:@selector(objectAtIndexedSubscript:)]) ? colorAtts[i] : nil;
        id pfObj = ca ? rdna4x_prop(ca, "pixelFormat") : nil;
        MTLPixelFormat pf = [pfObj respondsToSelector:@selector(unsignedIntegerValue)]
            ? (MTLPixelFormat)[pfObj unsignedIntegerValue] : MTLPixelFormatInvalid;
        _tileColorFmts[i] = pf;
        if (pf != MTLPixelFormatInvalid) _tileColorMask |= (1u << i);
    }
    return self;
}
- (BOOL)rdna4ValidateTensorMatrixBindings:(const RDNA4StageState *)st cb:(RDNA4CommandBuffer *)cb dev:(id)dev {
    if (!_tensorMatrix || !_tmCount) return YES;
    uint64_t matrixAddress[3] = {0}, matrixSize[3] = {0};
    uint32_t matrixCount = 0u, matrixOutput = UINT32_MAX;
    for (uint32_t i = 0; i < _tmCount && i < 3u; i++) {
        const uint32_t slot = _tmSlot[i];
        RDNA4BufSlot s = (st && slot < 31u && ((st->bufMask >> slot) & 1u)) ? st->buf[slot] : (RDNA4BufSlot){ 0 };
        RDNA4Buffer *backing = nil;
#if __has_include(<Metal/MTL4Compiler.h>)
        if (s.b && !s.off && [s.b device] == dev && matrixCount < 3u)
            backing = rdna4_mtl4_tensor_matrix_range(s.b, _tmType[i], &matrixAddress[matrixCount], &matrixSize[matrixCount]);
#else
        (void)dev;
#endif
        if (!backing || (_tmWrite[i] && [backing rdna4HostReadOnly])) {
            [cb rdna4Fail:@"Metal tensor matrix binding requires a live tensor with the requested access"];
            return NO;
        }
        if (_tmWrite[i]) matrixOutput = matrixCount;
        ++matrixCount;
        [cb rdna4RetainEncoded:backing];
    }
    if (matrixOutput != UINT32_MAX) {
        for (uint32_t i = 0; i < matrixCount; ++i) {
            if (i != matrixOutput &&
                rdna4_tensor_ranges_overlap(matrixAddress[i], matrixSize[i], matrixAddress[matrixOutput], matrixSize[matrixOutput])) {
                [cb rdna4Fail:@"Metal tensor matrix output overlaps an input"];
                return NO;
            }
        }
    }
    return YES;
}
static uint64_t gm_v4_compute_layout_hash(const rdna4x_v4_bind_plan_t *plan, const char *ep, BOOL pushDesc) {
    uint64_t h = gm_fnv1a64(&plan->nset0, sizeof(plan->nset0));
    if (plan->nset0 > 0u) {
        h = gm_fnv1a64_update(h, plan->set0, plan->nset0 * sizeof(plan->set0[0]));
    }
    h = gm_fnv1a64_update(h, &plan->nconstexpr, sizeof(plan->nconstexpr));
    if (plan->nconstexpr > 0u) {
        h = gm_fnv1a64_update(h, plan->constexpr_samplers, plan->nconstexpr * sizeof(plan->constexpr_samplers[0]));
    }
    const uint32_t tail[5] = {
        plan->uses_bindless_heap,
        plan->push_range_offset,
        plan->push_range_size,
        plan->push_stage_mask,
        pushDesc ? 1u : 0u,
    };
    h = gm_fnv1a64_update(h, tail, sizeof(tail));
    if (ep && ep[0]) h = gm_fnv1a64_update(h, ep, strlen(ep));
    return h;
}

static void gm_v4_extract_storage_slots(NSDictionary *meta, uint64_t storageSlots[2], BOOL *indirectOut) {
    storageSlots[0] = 0ull;
    storageSlots[1] = 0ull;
    NSDictionary *interface = meta[@"interface"];
    if (![interface isKindOfClass:NSDictionary.class]) interface = nil;
    NSArray *slots = interface[@"slots"];
    NSNumber *unbound = interface[@"unbound_storage_textures"];
    BOOL indirect = ![slots isKindOfClass:NSArray.class] ||
        ![unbound isKindOfClass:NSNumber.class] || unbound.boolValue;
    if (!indirect) {
        for (NSArray *entry in slots) {
            if (![entry isKindOfClass:NSArray.class] || entry.count != 2 ||
                ![entry[0] isKindOfClass:NSDictionary.class] || ![entry[1] isKindOfClass:NSDictionary.class]) {
                indirect = YES;
                break;
            }
            if (![entry[0][@"class"] isEqual:@"Texture"]) continue;
            NSDictionary *texture = entry[1][@"Texture"];
            NSNumber *slot = entry[0][@"index"];
            if (![texture isKindOfClass:NSDictionary.class] || ![texture[@"storage"] isKindOfClass:NSNumber.class] ||
                ![slot isKindOfClass:NSNumber.class] || slot.unsignedIntegerValue >= GM_STAGE_MAX_TEXS) {
                indirect = YES;
                break;
            }
            NSUInteger idx = slot.unsignedIntegerValue;
            if ([texture[@"storage"] boolValue]) storageSlots[idx / 64] |= UINT64_C(1) << (idx % 64);
        }
    }
    *indirectOut = indirect;
}

- (instancetype)initWithDevice:(id)dev function:(id)fn spv:(NSData *)spv meta:(NSDictionary *)meta fname:(NSString *)fname error:(NSError **)err {
    return [self initWithDevice:dev function:fn spv:spv metaData:nil meta:meta fname:fname error:err];
}
- (instancetype)initWithDevice:(id)dev function:(id)fn spv:(NSData *)spv metaData:(NSData *)metaData meta:(NSDictionary *)meta fname:(NSString *)fname error:(NSError **)err {
    self = [super init]; if (!self) return nil;
    _dev = dev; _lock = [NSLock new]; _variants = [NSMutableDictionary dictionary]; _pm4Variants = [NSMutableDictionary dictionary]; _icbVariants = [NSMutableDictionary dictionary]; _owned = [NSMutableArray array];
    if (!spv) { if (err) *err = rdna4_err(41, @"compute function SPIR-V is nil"); return nil; }
    if (!fname) fname = @"?";
    if (!rdna4_radv_open(err)) return nil;

    RDNA4LinkCtx *fnLk = fn ? rdna4_lk_for(fn) : nil;
    _ptgFn = fn;
    _ptgLk = fnLk;
    NSString *fnSha = (fnLk && fnLk->lsha.length == 64u) ? fnLk->lsha : (fn ? rdna4_fn_sha(fn) : nil);
    const char *fnShaStr = (fnSha.length == 64u) ? fnSha.UTF8String : NULL;

    NSData *metaJson = metaData;
    if (!metaJson.length) {
        if ([meta[@"abi_version"] unsignedIntValue] != RDNA4X_V4_ABI_VERSION) {
            if (err) *err = rdna4_err(62, [NSString stringWithFormat:@"compute '%@': metadata is not ABI v4", fname]);
            return nil;
        }
        NSError *jErr = nil;
        metaJson = [NSJSONSerialization dataWithJSONObject:meta options:0 error:&jErr];
        if (!metaJson.length) {
            if (err) *err = rdna4_err(62, [NSString stringWithFormat:@"v4 compute '%@': failed to serialize meta: %@", fname, jErr.localizedDescription ?: @"unknown"]);
            return nil;
        }
    }

    BOOL parsedCacheHit = NO;
    bool cachedNeedsDict = false;
    bool cachedHasRoSlots = false;
    uint32_t cachedRoSlots = 0u;
    if (fnShaStr && metaData.length && !meta) {
        parsedCacheHit = gm_xlate_memcache_get_v4_parsed(
            &RDNA4R.xlateCtx.memcache, fnShaStr, &_v4Plan, &cachedNeedsDict,
            &cachedHasRoSlots, &cachedRoSlots) ? YES : NO;
    }
    if (!parsedCacheHit) {
        char perr[256] = "";
        if (rdna4x_v4_bind_plan_parse((const char *)metaJson.bytes, metaJson.length, &_v4Plan, perr, sizeof perr) != 0) {
            if (err) *err = rdna4_err(62, [NSString stringWithFormat:@"v4 compute '%@': bind_plan parse failed: %s", fname, perr[0] ? perr : "invalid"]);
            return nil;
        }
    }
    rdna4x_v5_parse_facts_from_meta(metaJson, &_v5Facts);
    if (_v4Plan.uses_shader_log)
        _v4LogDict = [[RDNA4LogDictionary alloc] initWithMetadataJSON:metaJson];
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_KERNEL);
    if (!sp) {
        if (err) *err = rdna4_err(64, [NSString stringWithFormat:@"v4 compute '%@': bind_plan lacks kernel stage", fname]);
        return nil;
    }

    const BOOL needsDict = meta != nil || _v4Plan.uses_bindless_heap ||
        (parsedCacheHit ? cachedNeedsDict
                        : (rdna4x_v4_meta_needs_json_dict((const char *)metaJson.bytes, metaJson.length) != 0));
    if (!meta && needsDict) {
        meta = (fnShaStr != NULL) ? rdna4_meta_dict_for_sha(fnSha, metaJson) : nil;
        if (!meta) {
            id parsed = [NSJSONSerialization JSONObjectWithData:metaJson options:0 error:NULL];
            if ([parsed isKindOfClass:[NSDictionary class]]) meta = (NSDictionary *)parsed;
        }
    }

    const BOOL isWmma = meta && [meta[@"wmma"] isKindOfClass:[NSDictionary class]] && [meta[@"tensor_matrix"] isKindOfClass:[NSString class]];
    if (isWmma) {
        rdna4_tm_type tm;
        const char *tag = [(NSString *)meta[@"tensor_matrix"] UTF8String];
        NSArray *ls = [meta[@"local_size"] isKindOfClass:[NSArray class]] ? meta[@"local_size"] : nil;
        const uint32_t lx = ls.count == 3 ? (uint32_t)[ls[0] unsignedIntValue] : 0u;
        const uint32_t ly = ls.count == 3 ? (uint32_t)[ls[1] unsignedIntValue] : 0u;
        const uint32_t lz = ls.count == 3 ? (uint32_t)[ls[2] unsignedIntValue] : 0u;
        const rdna4dc_matrix_caps *mcaps = rdna4_device_caps().metal3.matrix;
        if (!rdna4_tm_parse(tag, &tm) ||
            !rdna4_tm_caps_ok(&tm, mcaps, RDNA4R.tensorMatrixWave32 ? 1 : 0,
                              RDNA4R.storageBuffer16BitAccess ? 1 : 0,
                              RDNA4R.storageBuffer8BitAccess ? 1 : 0,
                              (mcaps && (mcaps->types & RDNA4DC_MATRIX_BF16)) ? 1 : 0,
                              (mcaps && (mcaps->types & RDNA4DC_MATRIX_FP8)) ? 1 : 0) ||
            ![meta[@"kernel_dispatch"] isEqual:@"Workgroups"] ||
            !rdna4_tm_local_ok(lx, ly, lz, RDNA4R.lim.maxComputeWorkGroupInvocations) ||
            sp->required_subgroup_size != 32u || !sp->require_full_subgroups) {
            if (err) *err = rdna4_err(62, @"Metal tensor matrix configuration is unavailable on this device");
            return nil;
        }
        NSArray *bindings = [meta[@"bindings"] isKindOfClass:[NSArray class]] ? meta[@"bindings"] : nil;
        uint32_t slotMask = 0u, writes = 0u;
        for (id item in bindings) {
            if (![item isKindOfClass:[NSDictionary class]]) continue;
            if (![item[@"kind"] isEqual:@"StorageBuffer"]) continue;
            if (_tmCount >= 3u) {
                if (err) *err = rdna4_err(62, @"WMMA tensor matrix binding count exceeds limit");
                return nil;
            }
            NSNumber *bnum = [item[@"binding"] isKindOfClass:[NSNumber class]] ? item[@"binding"] : nil;
            if (!bnum) {
                if (err) *err = rdna4_err(62, @"WMMA tensor matrix metadata missing storage buffer binding slot");
                return nil;
            }
            const uint32_t bslot = bnum.unsignedIntValue;
            if (bslot >= 31u || (slotMask & (1u << bslot))) {
                if (err) *err = rdna4_err(62, @"Invalid or duplicate WMMA tensor matrix binding slot");
                return nil;
            }
            const BOOL writable = [item[@"access"] isEqual:@"ReadWrite"];
            if (!writable && ![item[@"access"] isEqual:@"ReadOnly"]) {
                if (err) *err = rdna4_err(62, @"Invalid WMMA tensor matrix access mode");
                return nil;
            }
            BOOL inPlan = NO;
            for (uint32_t si = 0u; si < _v4Plan.nset0; si++) {
                const rdna4x_v4_set0_binding_t *sb = &_v4Plan.set0[si];
                if (sb->binding == bslot && sb->slot_index == bslot &&
                    sb->vk_type == (uint32_t)VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
                    sb->source_kind == RDNA4X_V4_SET0_SRC_BUFFER &&
                    sb->slot_stage == RDNA4X_V4_STAGE_KERNEL) {
                    inPlan = YES;
                    break;
                }
            }
            if (!inPlan) {
                if (err) *err = rdna4_err(62, @"WMMA tensor matrix binding missing from ABI v4 bind_plan");
                return nil;
            }
            slotMask |= (1u << bslot);
            if (writable) writes++;
            _tmSlot[_tmCount] = bslot;
            _tmType[_tmCount] = (NSUInteger)(writable ? tm.mtlOut : tm.mtlIn);
            _tmWrite[_tmCount] = writable;
            _tmCount++;
        }
        if (!rdna4_tm_bindings_ok(_tmCount, slotMask, writes) || _v4Plan.nset0 != _tmCount) {
            if (err) *err = rdna4_err(62, @"WMMA tensor matrix metadata missing storage buffer bindings");
            return nil;
        }
        _tensorMatrix = YES;
        _wmmaFastPath = YES;
        _mode = 0;
        _local[0] = lx; _local[1] = ly; _local[2] = lz;
    } else {
        _mode = 1;
        _local[0] = 1u; _local[1] = 1u; _local[2] = 1u;
    }
    if (!rdna4_v4_create_set0_and_layout(&_v4Plan, &_dsl, &_pl, _v4ConstexprSamps, _v4ConstexprIdx, &_pushDesc, err))
        return nil;
    if (_v4Plan.uses_bindless_heap) {
        gm_v4_extract_storage_slots(meta, _storageSlots, &_indirectStorageImages);
        if (_indirectStorageImages && !(spv = rdna4_storage_alpha_shader(spv, err))) return nil;
    }
    _sm = rdna4_spv_module(spv.bytes, spv.length, "kernel-v4", err);
    if (!_sm) return nil;
    _spv = spv;
    gm_sha256_bytes(spv.bytes, spv.length, _spvSha);
    _hasSpvSha = YES;
    _isV4 = YES;
    _readonlyBufferSlots = (parsedCacheHit && cachedHasRoSlots)
        ? cachedRoSlots
        : gm_spv_readonly_compute_slots(spv.bytes, spv.length, &_v4Plan);
    _v4Plan.ro_slots = _readonlyBufferSlots;
    if (fnShaStr && (!parsedCacheHit || !cachedHasRoSlots)) {
        gm_xlate_memcache_put_v4_parsed(&RDNA4R.xlateCtx.memcache, fnShaStr, &_v4Plan,
                                         needsDict ? true : false, true, _readonlyBufferSlots);
    }
    _useDescBuf = gm_v4_plan_uses_desc_buf(&_v4Plan);
    _maxThreadsPerThreadgroup = rdna4_device_caps().invocations;
    _pcOff = _v4Plan.push_range_offset;
    _pcSize = _v4Plan.push_range_size;
    strlcpy(_ep, sp->entry[0] ? sp->entry : "main", sizeof _ep);
    _v4LayoutHash = gm_v4_compute_layout_hash(&_v4Plan, _ep, _pushDesc);
    _vftOwnerToken = rdna4_vft_next_owner_token();
    if (!rdna4x_parse_vft_from_meta(meta, &_vft, err)) return nil;
    _iftOwnerToken = rdna4_vft_next_owner_token();
    if (!rdna4_rt_parse_meta(meta, &_rt, err)) return nil;
    if (fn) rdna4_rt_fill_ift_from_link_ctx(fn, &_rt);

    if (!isWmma) {
        const rdna4rtr_pipeline_mode_t rtMode = rdna4rtr_parse_pipeline_mode(
            rdna4_is_ws() ? true : false, garnet_getenv("GARNET_RT_PIPELINE"));
        if (RDNA4R.tracePipeline &&
            rdna4rtr_rt_pipeline_mlas_allowed(_v4Plan.uses_multi_level_rt != 0u, RDNA4R.multiLevelRayTracing ? 1 : 0) &&
            rtMode != RDNA4RTR_PIPELINE_OFF) {
            const rdna4x_v4_xlib *xlib = rdna4x_v4_ensure_xlib(NULL);
            NSData *bc = rdna4_fn_bitcode_data(fn);
            if (xlib && xlib->rt_pipeline_profile && xlib->lower_rt_raygen && bc.length) {
                const uint32_t profile = xlib->rt_pipeline_profile((const uint8_t *)bc.bytes, bc.length);
                char xerr[256] = "";
                if (profile != 0u &&
                    rdna4rtr_pipeline_profile_enabled(rtMode, profile) &&
                    (profile & RDNA4RTR_PROFILE_TRIANGLE_MASK) &&
                    !(profile & RDNA4RTR_PROFILE_PROCEDURAL_ANY_HIT)) {
                    uint8_t *rgSpv = NULL; size_t rgLen = 0u;
                    if (xlib->lower_rt_raygen((const uint8_t *)spv.bytes, spv.length, 0u,
                                              &rgSpv, &rgLen, xerr, sizeof xerr) == 0 &&
                        rgSpv && rgLen >= 20u && !(rgLen & 3u)) {
                        NSData *trace = [NSData dataWithBytes:rgSpv length:rgLen];
                        xlib->freep(rgSpv, rgLen);
                        [self rdna4BuildV4TriangleTrace:trace profile:profile];
                    } else if (rgSpv) {
                        xlib->freep(rgSpv, rgLen);
                    }
                }
            }
        }
    }
    if (!isWmma && spv.length >= 20u && (spv.length & 3u) == 0u) {
        if (gm_wmma_classify_kernel(fname.UTF8String, &_v4Plan,
                                    (const uint32_t *)spv.bytes, spv.length / 4u, &_fast.wmma) &&
            _fast.wmma.op_kind == GM_WMMA_OP_CONV_NHWC_FP32 && _fast.wmma.conv_info.eligible) {
            _mpsWmma = _fast.wmma.conv_info;
        }
        (void)gm_mlx_wmma_classify_kernel(fname.UTF8String, &_v4Plan, NULL, &_mlxWmma);
    }
    RDNA4LOG("RDNA4ComputePipelineState(v4) %p '%s': set0=%u bindless=%u push=%u..+%uB argTbl=%uB spec=%u sg=%u mlas=%u%s%s%s%s",
             (__bridge void *)self, fname.UTF8String, _v4Plan.nset0, _v4Plan.uses_bindless_heap,
             _v4Plan.push_range_offset, _v4Plan.push_range_size, sp->argument_table_size, sp->nspec,
             sp->required_subgroup_size, _v4Plan.uses_multi_level_rt,
             _wmmaFastPath ? " [wmma]" : "",
             _tracePipeline ? " [rt-pipeline:v4-triangle]" : "",
             _mpsWmma.eligible ? " [mps-wmma]" : (_fast.wmma.eligible ? " [wmma-classified]" : ""),
             _mlxWmma.eligible ? " [mlx-wmma]" : "");
    return self;
}
- (void)rdna4BuildV4TriangleTrace:(NSData *)trace profile:(uint32_t)profile {
    VkDescriptorSetLayoutBinding bindings[RDNA4X_V4_MAX_SET0];
    for (uint32_t i = 0; i < _v4Plan.nset0 && i < RDNA4X_V4_MAX_SET0; i++) {
        const rdna4x_v4_set0_binding_t *b = &_v4Plan.set0[i];
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = b->binding,
            .descriptorType = (VkDescriptorType)b->vk_type,
            .descriptorCount = b->count ? b->count : 1u,
            .stageFlags = VK_SHADER_STAGE_RAYGEN_BIT_KHR,
        };
    }
    _tracePushDesc = rdna4x_v4_can_use_push_desc(
        (RDNA4R.pushDescExt && RDNA4R.cmdPushDescSet) ? 1 : 0, RDNA4R.maxPushDesc, &_v4Plan) ? YES : NO;
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = _tracePushDesc ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0u,
        .bindingCount = _v4Plan.nset0,
        .pBindings = _v4Plan.nset0 ? bindings : NULL,
    };
    if (vkCreateDescriptorSetLayout(RDNA4R.dev, &dci, NULL, &_traceDsl) != VK_SUCCESS) return;
    VkDescriptorSetLayout sets[2] = { _traceDsl, rdna4_v4_bindless_layout() };
    const uint32_t nsets = _v4Plan.uses_bindless_heap ? 2u : (_v4Plan.nset0 ? 1u : 0u);
    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_RAYGEN_BIT_KHR,
        .offset = _v4Plan.push_range_offset,
        .size = _v4Plan.push_range_size,
    };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = nsets,
        .pSetLayouts = nsets ? sets : NULL,
        .pushConstantRangeCount = _v4Plan.push_range_size ? 1u : 0u,
        .pPushConstantRanges = _v4Plan.push_range_size ? &pcr : NULL,
    };
    if (vkCreatePipelineLayout(RDNA4R.dev, &lci, NULL, &_traceLayout) != VK_SUCCESS) {
        vkDestroyDescriptorSetLayout(RDNA4R.dev, _traceDsl, NULL);
        _traceDsl = VK_NULL_HANDLE;
        return;
    }
    VkShaderModule raygen = rdna4_spv_module(trace.bytes, trace.length, "v4 triangle raygen", NULL);
    VkShaderModule miss = rdna4_spv_module(rdna4_triangle_miss_spv, sizeof(rdna4_triangle_miss_spv), "v4 triangle miss", NULL);
    VkShaderModule hit = rdna4_spv_module(rdna4_triangle_hit_spv, sizeof(rdna4_triangle_hit_spv), "v4 triangle hit", NULL);
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint64_t compileStart = rdna4_now();
    if (raygen && miss && hit) {
        const rdna4rtr_rt_hit_group_desc hg = {
            .procedural = false, .closest_hit = hit, .closest_hit_entry = "main",
        };
        const rdna4rtr_rt_pipeline_desc desc = {
            .raygen = raygen, .raygen_entry = _ep,
            .miss = miss, .miss_entry = "main",
            .hit_groups = &hg, .hit_group_count = 1u,
            .max_recursion_depth = 1u,
            .allow_multi_level = rdna4rtr_rt_pipeline_allow_multi_level(
                _v4Plan.uses_multi_level_rt != 0u, RDNA4R.multiLevelRayTracing ? 1 : 0) != 0,
        };
        result = rdna4rtr_rt_pipeline_create(RDNA4R.createTracePipeline, RDNA4R.dev, RDNA4R.pc,
                                             _traceLayout, &desc, &pipeline);
    }
    uint64_t compileNs = rdna4_now() - compileStart;
    if (raygen) vkDestroyShaderModule(RDNA4R.dev, raygen, NULL);
    if (miss) vkDestroyShaderModule(RDNA4R.dev, miss, NULL);
    if (hit) vkDestroyShaderModule(RDNA4R.dev, hit, NULL);
    if (result == VK_SUCCESS) {
        const VkPhysicalDeviceRayTracingPipelinePropertiesKHR props = RDNA4R.traceProperties;
        const rdna4rtr_sbt_limits limits = {
            props.shaderGroupHandleSize, props.shaderGroupHandleAlignment,
            props.shaderGroupBaseAlignment, props.maxShaderGroupStride
        };
        const VkDeviceSize cap = rdna4rtr_sbt_capacity(&limits, 1u, 0u);
        _traceSBT = cap ? [[RDNA4Buffer alloc] initWithDevice:_dev length:cap options:MTLResourceStorageModeShared error:NULL] : nil;
        result = _traceSBT ? rdna4rtr_triangle_sbt(RDNA4R.traceGroupHandles, RDNA4R.dev, pipeline, &limits,
            [_traceSBT gpuAddress], cap, [_traceSBT contents], _traceRegions) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (result == VK_SUCCESS) {
        _tracePipeline = pipeline;
        _traceProfile = profile;
        _traceHitGroupCount = 1u;
        rdna4_pc_maybe_save_after_compile(compileNs, "v4-triangle-trace-compile");
    } else {
        if (pipeline) vkDestroyPipeline(RDNA4R.dev, pipeline, NULL);
        _traceSBT = nil;
        vkDestroyPipelineLayout(RDNA4R.dev, _traceLayout, NULL); _traceLayout = VK_NULL_HANDLE;
        vkDestroyDescriptorSetLayout(RDNA4R.dev, _traceDsl, NULL); _traceDsl = VK_NULL_HANDLE;
        RDNA4LOG("v4 triangle tracing unavailable (%d); using ray query", result);
    }
}
- (BOOL)rdna4V4TraceCommand:(VkCommandBuffer)cmd cb:(RDNA4CommandBuffer *)cb dev:(id)dev stageState:(const RDNA4StageState *)st pushBuf:(const uint8_t *)pushBuf extent:(const uint32_t *)extent {
    if (!_isV4 || !_tracePipeline || !_traceLayout || !RDNA4R.cmdTraceRays || !extent) return NO;
    if (_v4Plan.nset0 > 0u) {
        if (!rdna4_v4_bind_set0(cb, dev, cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _traceLayout, _traceDsl, _tracePushDesc, &_v4Plan, NULL, NULL, st))
            return NO;
    }
    if (_v4Plan.uses_bindless_heap) {
        VkDescriptorSet heapSet = rdna4_v4_bindless_set();
        if (!heapSet) return NO;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _traceLayout, 1u, 1u, &heapSet, 0u, NULL);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _tracePipeline);
    if (_v4Plan.push_range_size > 0u && pushBuf) {
        vkCmdPushConstants(cmd, _traceLayout, VK_SHADER_STAGE_RAYGEN_BIT_KHR,
                           _v4Plan.push_range_offset, _v4Plan.push_range_size,
                           pushBuf + _v4Plan.push_range_offset);
    }
    RDNA4R.cmdTraceRays(cmd, &_traceRegions[0], &_traceRegions[1], &_traceRegions[2], &_traceRegions[3],
                        extent[0], extent[1], extent[2]);
    return YES;
}
static id<NSCopying> gm_v4_compute_variant_key(const rdna4x_v4_stage_plan_t *sp,
                                               int mode,
                                               const uint32_t *l,
                                               BOOL multiRegion,
                                               const uint32_t *tgLens,
                                               uint32_t tgCount,
                                               uint64_t sparseLo,
                                               uint64_t sparseHi,
                                               BOOL storageAlpha) {
    uint64_t key = mode ? ((uint64_t)l[0] | ((uint64_t)l[1] << 20) | ((uint64_t)l[2] << 40) |
                           ((uint64_t)(multiRegion ? 1u : 0u) << 62))
                        : 0ull;
    if (storageAlpha) key |= UINT64_C(1) << 63;
    NSMutableArray *ka = nil;
    for (uint32_t i = 0; i < sp->nspec; i++) {
        if (sp->spec[i].kind == RDNA4X_V4_SPEC_TG_LENGTH) {
            if (!ka) { ka = [NSMutableArray arrayWithObject:@(key)]; }
            const uint32_t idx = sp->spec[i].index;
            const uint32_t val = (tgLens && idx < tgCount) ? tgLens[idx] : sp->spec[i].default_val;
            [ka addObject:@(val)];
        } else if (sp->spec[i].kind == RDNA4X_V4_SPEC_SPARSE_TEXTURE) {
            if (!ka) { ka = [NSMutableArray arrayWithObject:@(key)]; }
            const uint32_t idx = sp->spec[i].index;
            const uint32_t val = (idx < 64u) ? (uint32_t)((sparseLo >> idx) & 1ull)
                               : (idx < 128u) ? (uint32_t)((sparseHi >> (idx - 64u)) & 1ull)
                               : sp->spec[i].default_val;
            [ka addObject:@(val)];
        }
    }
    return ka ? (id<NSCopying>)[ka copy] : (id<NSCopying>)@(key);
}

static VkPipeline gm_v4_fast_cache_lookup(const gm_local_pso_fast_t *fc,
                                        const uint32_t l[3],
                                        BOOL multiRegion,
                                        uint32_t tgCount,
                                        const uint32_t *tgLens,
                                        uint64_t sparseLo,
                                        uint64_t sparseHi,
                                        BOOL storageAlpha) {
    if (!fc || storageAlpha || tgCount > 1u) return VK_NULL_HANDLE;
    const uint32_t tg0Val = (tgCount == 1u && tgLens) ? tgLens[0] : 0u;
    const uint8_t mrFlag = multiRegion ? 1u : 0u;
    for (uint32_t fi = 0u; fi < GM_COMPUTE_PSO_FAST_SLOTS; ++fi) {
        const gm_local_pso_fast_slot_t *fs = &fc->slots[fi];
        uintptr_t fp = atomic_load_explicit(&fs->pipe, memory_order_acquire);
        if (!fp) break;
        if (fs->local[0] == l[0] && fs->local[1] == l[1] && fs->local[2] == l[2] &&
            fs->multi_region == mrFlag && fs->tg_count == tgCount && fs->tg0 == tg0Val &&
            fs->sparse_lo == sparseLo && fs->sparse_hi == sparseHi) {
            return (VkPipeline)fp;
        }
    }
    return VK_NULL_HANDLE;
}

- (VkPipeline)rdna4V4GetOrCompileVariant:(const rdna4x_v4_bind_plan_t *)plan
                                   stage:(const rdna4x_v4_stage_plan_t *)sp
                                  module:(VkShaderModule)sm
                                     spv:(NSData *)spv
                                  spvSha:(const uint8_t[32])spvSha
                               hasSpvSha:(BOOL)hasSpvSha
                            alphaModSlot:(VkShaderModule *)alphaModSlot
                                  layout:(VkPipelineLayout)pl
                              layoutHash:(uint64_t)layoutHash
                              useDescBuf:(BOOL)useDescBuf
                                      ep:(const char *)ep
                                variants:(NSMutableDictionary *)variants
                           ownedVariants:(NSMutableArray<NSValue *> *)ownedVariants
                               fastCache:(gm_local_pso_fast_t *)fastCache
                               isPartial:(BOOL)isPartial
                                   local:(const uint32_t *)l
                             multiRegion:(BOOL)multiRegion
                               tgLengths:(const uint32_t *)tgLens
                                 tgCount:(uint32_t)tgCount
                                sparseLo:(uint64_t)sparseLo
                                sparseHi:(uint64_t)sparseHi
                            storageAlpha:(BOOL)storageAlpha GM_OBJC_DIRECT {
    const BOOL fastEligible = !storageAlpha && tgCount <= 1u;
    const uint32_t tg0Val = (tgCount == 1u && tgLens) ? tgLens[0] : 0u;
    const uint8_t mrFlag = multiRegion ? 1u : 0u;
    const BOOL useWm = !isPartial && _tensorMatrix;
    const int effMode = isPartial ? 1 : _mode;
    id<NSCopying> k = gm_v4_compute_variant_key(sp, effMode, l, multiRegion, tgLens, tgCount, sparseLo, sparseHi, storageAlpha);
    uint64_t compileNs = 0; BOOL compiledOk = NO;
    [_lock lock];
    NSValue *v = variants[k];
    if (!v) {
        rdna4x_v4_spec_ctx_t sctx;
        memset(&sctx, 0, sizeof sctx);
        sctx.local_xyz[0] = l[0]; sctx.local_xyz[1] = l[1]; sctx.local_xyz[2] = l[2];
        sctx.multi_region = multiRegion ? 1 : 0;
        sctx.tg_lengths = tgLens;
        sctx.tg_length_count = tgCount;
        sctx.sparse_tex_mask_lo = sparseLo;
        sctx.sparse_tex_mask_hi = sparseHi;
        VkSpecializationMapEntry entries[RDNA4X_V4_MAX_SPEC];
        uint32_t vals[RDNA4X_V4_MAX_SPEC];
        VkSpecializationInfo si;
        if (rdna4x_v4_build_vk_spec(sp, &sctx, entries, vals, &si) != 0) {
            [_lock unlock];
            return VK_NULL_HANDLE;
        }
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sgCi;
        VkPipelineShaderStageCreateFlags stageFlags = 0u;
        int chainSg = 0;
        if (useWm) {
            sgCi = (VkPipelineShaderStageRequiredSubgroupSizeCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
                .requiredSubgroupSize = 32u,
            };
            stageFlags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
            chainSg = 1;
        } else {
            rdna4x_v4_compute_subgroup_config(
                sp->required_subgroup_size,
                sp->require_full_subgroups != 0u ? 1 : 0,
                sp->allow_varying_subgroup_size != 0u ? 1 : 0,
                RDNA4R.subgroupSizeControl ? 1 : 0,
                RDNA4R.computeFullSubgroups ? 1 : 0,
                RDNA4R.minSubgroupSize, RDNA4R.maxSubgroupSize,
                l, &sgCi, &stageFlags, &chainSg);
        }
        const BOOL captureBinary = (RDNA4R.pipelineBinary && RDNA4R.pm4CacheReady) ? YES : NO;
        rdna4x_v4_pipeline_flags2_t mlasFlags2 = {0};
        const void *pipeNext = rdna4x_v4_fill_mlas_create_flags2(
            &mlasFlags2, NULL, (plan->uses_multi_level_rt && RDNA4R.multiLevelRayTracing) ? 1 : 0);
        VkPipelineCreateFlags ciFlags = useDescBuf ? VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u;
        if (pipeNext == &mlasFlags2) {
            if (useDescBuf) mlasFlags2.flags |= (uint64_t)VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;
#ifdef VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR
            if (captureBinary) mlasFlags2.flags |= (uint64_t)VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR;
#endif
            ciFlags = 0u;
        }
#ifdef VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR
        else if (captureBinary) {
            memset(&mlasFlags2, 0, sizeof(mlasFlags2));
            mlasFlags2.sType = (VkStructureType)RDNA4X_VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO;
            mlasFlags2.pNext = pipeNext;
            mlasFlags2.flags = (uint64_t)VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR |
                               (useDescBuf ? (uint64_t)VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0ull);
            pipeNext = &mlasFlags2;
            ciFlags = 0u;
        }
#endif
        VkPipelineCreationFeedback pipeFb = {0};
        VkPipelineCreationFeedback stageFb = {0};
        VkPipelineCreationFeedbackCreateInfo fbInfo = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
            .pNext = pipeNext,
            .pPipelineCreationFeedback = &pipeFb,
            .pipelineStageCreationFeedbackCount = 1u,
            .pPipelineStageCreationFeedbacks = &stageFb,
        };
        VkShaderModule module = sm;
        if (storageAlpha) {
            if (!*alphaModSlot) {
                NSData *shader = rdna4_storage_alpha_shader(spv, NULL);
                if (shader) *alphaModSlot = shader == spv ? sm : rdna4_spv_module(shader.bytes, shader.length, "storage-alpha", NULL);
            }
            module = *alphaModSlot;
            if (!module) { [_lock unlock]; return VK_NULL_HANDLE; }
        }

        gm_comp_pipe_key_t pipeKey;
        const BOOL canSharePipe = (hasSpvSha && RDNA4R.pipeMgr.comp_pso_cache_on &&
                                   si.mapEntryCount <= GM_COMP_PIPE_MAX_SPEC) ? YES : NO;
        if (canSharePipe) {
            memset(&pipeKey, 0, sizeof(pipeKey));
            pipeKey.dev = RDNA4R.dev;
            memcpy(pipeKey.spv_sha, spvSha, sizeof(pipeKey.spv_sha));
            pipeKey.layout_hash = layoutHash;
            pipeKey.pipeline_flags = (uint64_t)ciFlags |
                                     ((pipeNext == &mlasFlags2) ? mlasFlags2.flags : 0ull) |
                                     (useDescBuf ? (UINT64_C(1) << 60) : 0ull) |
                                     (captureBinary ? (UINT64_C(1) << 61) : 0ull) |
                                     (storageAlpha ? (UINT64_C(1) << 62) : 0ull) |
                                     (useWm ? (UINT64_C(1) << 63) : 0ull);
            pipeKey.stage_flags = (uint32_t)stageFlags;
            pipeKey.req_subgroup_size = chainSg ? sgCi.requiredSubgroupSize : 0u;
            pipeKey.local[0] = l[0];
            pipeKey.local[1] = l[1];
            pipeKey.local[2] = l[2];
            pipeKey.spec_count = si.mapEntryCount;
            if (si.mapEntryCount > 0u) {
                memcpy(pipeKey.spec_vals, vals, si.mapEntryCount * sizeof(vals[0]));
            }
            gm_comp_pipe_entry_t *cachedEntry = gm_comp_pipe_cache_lookup(&RDNA4R.pipeMgr, &pipeKey);
            if (cachedEntry) {
                VkPipeline hitP = cachedEntry->pipeline;
                if (!_sharedPipeEntries) _sharedPipeEntries = [NSMutableArray array];
                [_sharedPipeEntries addObject:[NSValue valueWithPointer:(void *)cachedEntry]];
                v = [NSValue valueWithPointer:(void *)hitP];
                variants[k] = v;
                if (!isPartial && RDNA4R.hotpathRouter.pm4_compute_enabled && _pm4Variants) {
                    radv_darwin_compute_pm4_v1 pm4Info;
                    if (gm_hotpath_export_compute_pm4(&RDNA4R.hotpathRouter, hitP, &pm4Info, NULL)) {
                        _pm4Variants[k] = [NSData dataWithBytes:&pm4Info length:sizeof(pm4Info)];
                    } else {
                        _pm4Variants[k] = [NSNull null];
                    }
                }
                if (!isPartial && _nCompiledLocals < 32u) {
                    BOOL seen = NO;
                    for (uint32_t ciIdx = 0; ciIdx < _nCompiledLocals; ciIdx++) {
                        if (_compiledLocals[ciIdx][0] == l[0] && _compiledLocals[ciIdx][1] == l[1] && _compiledLocals[ciIdx][2] == l[2]) {
                            seen = YES; break;
                        }
                    }
                    if (!seen) {
                        _compiledLocals[_nCompiledLocals][0] = l[0];
                        _compiledLocals[_nCompiledLocals][1] = l[1];
                        _compiledLocals[_nCompiledLocals][2] = l[2];
                        _nCompiledLocals++;
                    }
                }
            }
        }
        if (!v) {
        VkComputePipelineCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = RDNA4R.pipelineCreationFeedback ? &fbInfo : pipeNext,
            .flags = ciFlags,
            .layout = pl,
            .stage = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = chainSg ? &sgCi : NULL,
                .flags = stageFlags,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = module,
                .pName = ep,
                .pSpecializationInfo = si.mapEntryCount ? &si : NULL,
            },
        };
        VkPipelineCache pc = RDNA4R.pc;
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
        pc = rdna4_ba_vkcache();
#endif
        VkPipeline p = VK_NULL_HANDLE;
        uint64_t t_ = rdna4_now();
        VkResult r = rdna4_create_compute_pipeline_guarded(RDNA4R.dev, pc, &ci, spv.length, &p);
        compileNs = rdna4_now() - t_;
        rdna4t_add(&T1.cmp, compileNs);
        int fbHit = -1;
        if (r == VK_SUCCESS && RDNA4R.pipelineCreationFeedback) {
            uint64_t stageDur = (stageFb.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) ? stageFb.duration : 0ull;
            fbHit = rdna4t_pipe_fb_record(&T1.cmpFb, (uint32_t)pipeFb.flags, pipeFb.duration, stageDur);
        }
        if (fbHit != 1) atomic_fetch_add(&rdna4_pipes_new, 1);
        if (r != VK_SUCCESS) {
            RDNA4LOG_ERR("v4 vkCreateComputePipelines%s(local %u,%u,%u) = %d",
                         isPartial ? "(ptg)" : "", l[0], l[1], l[2], (int)r);
        } else {
            compiledOk = YES;
            if (canSharePipe) {
                bool inserted = false;
                gm_comp_pipe_entry_t *entry = gm_comp_pipe_cache_insert_or_get(
                    &RDNA4R.pipeMgr, &pipeKey, p, &inserted);
                if (entry) {
                    if (!inserted) {
                        vkDestroyPipeline(RDNA4R.dev, p, NULL);
                        p = entry->pipeline;
                    }
                    if (!_sharedPipeEntries) _sharedPipeEntries = [NSMutableArray array];
                    [_sharedPipeEntries addObject:[NSValue valueWithPointer:(void *)entry]];
                } else {
                    [ownedVariants addObject:[NSValue valueWithPointer:(void *)p]];
                }
            } else {
                [ownedVariants addObject:[NSValue valueWithPointer:(void *)p]];
            }
            v = [NSValue valueWithPointer:(void *)p];
            variants[k] = v;
            /* Export resident Mesa 27 ACO compute ISA VA + register/SGPR ABI while keeping
             * VkPipeline p alive in variants[k] so code_va remains resident until dealloc. */
            if (!isPartial && RDNA4R.hotpathRouter.pm4_compute_enabled && _pm4Variants) {
                radv_darwin_compute_pm4_v1 pm4Info;
                if (gm_hotpath_export_compute_pm4(&RDNA4R.hotpathRouter, p, &pm4Info, NULL)) {
                    _pm4Variants[k] = [NSData dataWithBytes:&pm4Info length:sizeof(pm4Info)];
                } else {
                    _pm4Variants[k] = [NSNull null];
                }
            }
            if (!isPartial && _nCompiledLocals < 32u) {
                BOOL seen = NO;
                for (uint32_t ciIdx = 0; ciIdx < _nCompiledLocals; ciIdx++) {
                    if (_compiledLocals[ciIdx][0] == l[0] && _compiledLocals[ciIdx][1] == l[1] && _compiledLocals[ciIdx][2] == l[2]) {
                        seen = YES; break;
                    }
                }
                if (!seen) {
                    _compiledLocals[_nCompiledLocals][0] = l[0];
                    _compiledLocals[_nCompiledLocals][1] = l[1];
                    _compiledLocals[_nCompiledLocals][2] = l[2];
                    _nCompiledLocals++;
                }
            }
        }
        }
    }
    if (v && fastEligible && fastCache && fastCache->count < GM_COMPUTE_PSO_FAST_SLOTS) {
        BOOL dup = NO;
        for (uint32_t fi = 0u; fi < fastCache->count; ++fi) {
            const gm_local_pso_fast_slot_t *fs = &fastCache->slots[fi];
            if (fs->local[0] == l[0] && fs->local[1] == l[1] && fs->local[2] == l[2] &&
                fs->multi_region == mrFlag && fs->tg_count == tgCount && fs->tg0 == tg0Val &&
                fs->sparse_lo == sparseLo && fs->sparse_hi == sparseHi) {
                dup = YES;
                break;
            }
        }
        if (!dup) {
            gm_local_pso_fast_slot_t *fs = &fastCache->slots[fastCache->count];
            fs->local[0] = l[0];
            fs->local[1] = l[1];
            fs->local[2] = l[2];
            fs->tg0 = tg0Val;
            fs->tg_count = tgCount;
            fs->multi_region = mrFlag;
            fs->sparse_lo = sparseLo;
            fs->sparse_hi = sparseHi;
            atomic_store_explicit(&fs->pipe, (uintptr_t)v.pointerValue, memory_order_release);
            fastCache->count++;
        }
    }
    [_lock unlock];
    if (compiledOk) rdna4_pc_maybe_save_after_compile(compileNs, isPartial ? "compute-v4-ptg-compile" : "compute-v4-compile");
    return v ? (VkPipeline)v.pointerValue : VK_NULL_HANDLE;
}

- (VkPipeline)rdna4V4PipelineForLocal:(const uint32_t *)l multiRegion:(BOOL)multiRegion tgLengths:(const uint32_t *)tgLens tgCount:(uint32_t)tgCount {
    return [self rdna4V4PipelineForLocal:l multiRegion:multiRegion tgLengths:tgLens tgCount:tgCount sparseLo:0ull sparseHi:0ull storageAlpha:NO];
}
- (VkPipeline)rdna4V4PipelineForLocal:(const uint32_t *)l multiRegion:(BOOL)multiRegion tgLengths:(const uint32_t *)tgLens tgCount:(uint32_t)tgCount sparseLo:(uint64_t)sparseLo sparseHi:(uint64_t)sparseHi storageAlpha:(BOOL)storageAlpha {
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_KERNEL);
    if (!sp || !l) return VK_NULL_HANDLE;
    rdna4dc_caps caps = rdna4_device_caps();
    if (!rdna4dc_workgroup_ok(&caps, l[0], l[1], l[2])) {
        RDNA4LOG("v4 compute pipeline: local size %u,%u,%u exceeds device limits", l[0], l[1], l[2]);
        return VK_NULL_HANDLE;
    }
    if (_mode == 0 && (l[0] != _local[0] || l[1] != _local[1] || l[2] != _local[2])) {
        RDNA4LOG("v4 compute pipeline: fixed local size %u,%u,%u != requested %u,%u,%u",
                 _local[0], _local[1], _local[2], l[0], l[1], l[2]);
        return VK_NULL_HANDLE;
    }
    VkPipeline fast = gm_v4_fast_cache_lookup(&_v4FastCache, l, multiRegion, tgCount, tgLens, sparseLo, sparseHi, storageAlpha);
    if (fast != VK_NULL_HANDLE) return fast;
    if (!_ownedVariants) {
        [_lock lock];
        if (!_ownedVariants) _ownedVariants = [NSMutableArray array];
        [_lock unlock];
    }
    return [self rdna4V4GetOrCompileVariant:&_v4Plan
                                      stage:sp
                                     module:_sm
                                        spv:_spv
                                     spvSha:_spvSha
                                  hasSpvSha:_hasSpvSha
                               alphaModSlot:&_storageAlphaModule
                                     layout:_pl
                                 layoutHash:_v4LayoutHash
                                 useDescBuf:_useDescBuf
                                         ep:_ep
                                   variants:_variants
                              ownedVariants:_ownedVariants
                                  fastCache:&_v4FastCache
                                  isPartial:NO
                                      local:l
                                multiRegion:multiRegion
                                  tgLengths:tgLens
                                    tgCount:tgCount
                                   sparseLo:sparseLo
                                   sparseHi:sparseHi
                               storageAlpha:storageAlpha];
}
- (void)rdna4CleanupPartialLocked {
    if (RDNA4R.ok) {
        for (uint32_t i = 0; i < _ptgV4Plan.nconstexpr && i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; i++) {
            rdna4_v4_release_constexpr_sampler(_ptgConstexprIdx[i], _ptgConstexprSamps[i]);
            _ptgConstexprIdx[i] = 0u;
            _ptgConstexprSamps[i] = VK_NULL_HANDLE;
        }
        for (NSValue *pv in _ptgOwnedVariants) vkDestroyPipeline(RDNA4R.dev, (VkPipeline)pv.pointerValue, NULL);
        if (_ptgPl) vkDestroyPipelineLayout(RDNA4R.dev, _ptgPl, NULL);
        if (_ptgDsl) {
            gm_v4_desc_buf_layout_forget(_ptgDsl);
            vkDestroyDescriptorSetLayout(RDNA4R.dev, _ptgDsl, NULL);
        }
        if (_ptgStorageAlphaModule && _ptgStorageAlphaModule != _ptgSm) {
            vkDestroyShaderModule(RDNA4R.dev, _ptgStorageAlphaModule, NULL);
        }
        if (_ptgSm) vkDestroyShaderModule(RDNA4R.dev, _ptgSm, NULL);
    }
    _ptgPl = VK_NULL_HANDLE;
    _ptgDsl = VK_NULL_HANDLE;
    _ptgStorageAlphaModule = VK_NULL_HANDLE;
    _ptgSm = VK_NULL_HANDLE;
    _ptgSpv = nil;
    [_ptgOwnedVariants removeAllObjects];
    [_ptgVariants removeAllObjects];
}
- (BOOL)rdna4V4PreparePartialPlan:(const rdna4x_v4_bind_plan_t **)planOut
                           layout:(VkPipelineLayout *)layoutOut
                              dsl:(VkDescriptorSetLayout *)dslOut
                         pushDesc:(BOOL *)pushDescOut
                  indirectStorage:(BOOL *)indirectStorageOut
                     storageSlots:(const uint64_t **)storageSlotsOut
                 constexprIndices:(const uint32_t **)constexprIdxOut {
    if (!_isV4 || !_ptgFn || _mode == 0) return NO;
    uint8_t cur = atomic_load_explicit(&_ptgState, memory_order_acquire);
    if (cur == 2u) return NO;
    if (cur == 0u) {
        [_lock lock];
        cur = atomic_load_explicit(&_ptgState, memory_order_relaxed);
        if (cur == 0u) {
            BOOL ok = NO;
            NSData *ptgSpv = nil;
            NSData *ptgMetaJson = nil;
            NSDictionary *ptgMeta = nil;
            NSError *ptgErr = nil;
            char perr[256] = "";
            if (rdna4x_v4_translate_compute_partial(_ptgFn, _ptgLk, &ptgSpv, &ptgMetaJson, &ptgMeta, &ptgErr) &&
                ptgSpv.length >= 20u && (ptgSpv.length & 3u) == 0u && ptgMetaJson.length >= 2u &&
                rdna4x_v4_bind_plan_parse((const char *)ptgMetaJson.bytes, ptgMetaJson.length, &_ptgV4Plan, perr, sizeof perr) == 0 &&
                _ptgV4Plan.uses_partial_threadgroups != 0u) {
                const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&_ptgV4Plan, RDNA4X_V4_STAGE_KERNEL);
                if (sp) {
                    if (!ptgMeta && _ptgV4Plan.uses_bindless_heap) {
                        id parsed = [NSJSONSerialization JSONObjectWithData:ptgMetaJson options:0 error:NULL];
                        if ([parsed isKindOfClass:[NSDictionary class]]) ptgMeta = (NSDictionary *)parsed;
                    }
                    if (rdna4_v4_create_set0_and_layout(&_ptgV4Plan, &_ptgDsl, &_ptgPl,
                                                        _ptgConstexprSamps, _ptgConstexprIdx,
                                                        &_ptgPushDesc, NULL)) {
                        BOOL storageOk = YES;
                        if (_ptgV4Plan.uses_bindless_heap) {
                            gm_v4_extract_storage_slots(ptgMeta, _ptgStorageSlots, &_ptgIndirectStorageImages);
                            if (_ptgIndirectStorageImages) {
                                ptgSpv = rdna4_storage_alpha_shader(ptgSpv, NULL);
                                if (!ptgSpv) storageOk = NO;
                            }
                        }
                        if (storageOk) {
                            _ptgSm = rdna4_spv_module(ptgSpv.bytes, ptgSpv.length, "kernel-v4-ptg", NULL);
                            if (_ptgSm != VK_NULL_HANDLE) {
                                _ptgSpv = ptgSpv;
                                gm_sha256_bytes(ptgSpv.bytes, ptgSpv.length, _ptgSpvSha);
                                _ptgHasSpvSha = YES;
                                _ptgUseDescBuf = gm_v4_plan_uses_desc_buf(&_ptgV4Plan);
                                _ptgGridTiles = (_ptgV4Plan.uses_grid_tiles != 0u);
                                strlcpy(_ptgEp, sp->entry[0] ? sp->entry : "main", sizeof _ptgEp);
                                _ptgLayoutHash = gm_v4_compute_layout_hash(&_ptgV4Plan, _ptgEp, _ptgPushDesc);
                                _ptgVariants = [NSMutableDictionary dictionary];
                                _ptgOwnedVariants = [NSMutableArray array];
                                ok = YES;
                            }
                        }
                    }
                }
            } else if (ptgErr) {
                RDNA4LOG("partial-threadgroups compute variant skipped: %s",
                         ptgErr.localizedDescription.UTF8String ?: "refused");
            }
            if (!ok) {
                [self rdna4CleanupPartialLocked];
                cur = 2u;
            } else {
                cur = 1u;
            }
            atomic_store_explicit(&_ptgState, cur, memory_order_release);
        }
        [_lock unlock];
    }
    if (cur != 1u) return NO;
    if (planOut) *planOut = &_ptgV4Plan;
    if (layoutOut) *layoutOut = _ptgPl;
    if (dslOut) *dslOut = _ptgDsl;
    if (pushDescOut) *pushDescOut = _ptgPushDesc;
    if (indirectStorageOut) *indirectStorageOut = _ptgIndirectStorageImages;
    if (storageSlotsOut) *storageSlotsOut = _ptgStorageSlots;
    if (constexprIdxOut) *constexprIdxOut = _ptgConstexprIdx;
    return YES;
}
- (VkPipeline)rdna4V4PartialPipelineForLocal:(const uint32_t[3])l multiRegion:(BOOL)multiRegion tgLengths:(const uint32_t *)tgLens tgCount:(uint32_t)tgCount sparseLo:(uint64_t)sparseLo sparseHi:(uint64_t)sparseHi storageAlpha:(BOOL)storageAlpha {
    if (atomic_load_explicit(&_ptgState, memory_order_acquire) != 1u || !l) return VK_NULL_HANDLE;
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&_ptgV4Plan, RDNA4X_V4_STAGE_KERNEL);
    if (!sp) return VK_NULL_HANDLE;
    rdna4dc_caps caps = rdna4_device_caps();
    if (!rdna4dc_workgroup_ok(&caps, l[0], l[1], l[2])) {
        RDNA4LOG("v4 ptg compute pipeline: local size %u,%u,%u exceeds device limits", l[0], l[1], l[2]);
        return VK_NULL_HANDLE;
    }
    VkPipeline fast = gm_v4_fast_cache_lookup(&_ptgFastCache, l, multiRegion, tgCount, tgLens, sparseLo, sparseHi, storageAlpha);
    if (fast != VK_NULL_HANDLE) return fast;
    return [self rdna4V4GetOrCompileVariant:&_ptgV4Plan
                                      stage:sp
                                     module:_ptgSm
                                        spv:_ptgSpv
                                     spvSha:_ptgSpvSha
                                  hasSpvSha:_ptgHasSpvSha
                               alphaModSlot:&_ptgStorageAlphaModule
                                     layout:_ptgPl
                                 layoutHash:_ptgLayoutHash
                                 useDescBuf:_ptgUseDescBuf
                                         ep:_ptgEp
                                   variants:_ptgVariants
                              ownedVariants:_ptgOwnedVariants
                                  fastCache:&_ptgFastCache
                                  isPartial:YES
                                      local:l
                                multiRegion:multiRegion
                                  tgLengths:tgLens
                                    tgCount:tgCount
                                   sparseLo:sparseLo
                                   sparseHi:sparseHi
                               storageAlpha:storageAlpha];
}
- (BOOL)rdna4V4PM4ExportForLocal:(const uint32_t[3])local multiRegion:(BOOL)multiRegion tgLengths:(const uint32_t *)tgLengths tgCount:(uint32_t)tgCount outInfo:(radv_darwin_compute_pm4_v1 *)outInfo {
    if (outInfo) memset(outInfo, 0, sizeof(*outInfo));
    if (!outInfo || !local || !_isV4 || !RDNA4R.hotpathRouter.pm4_compute_enabled) return NO;
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_KERNEL);
    if (!sp) return NO;
    VkPipeline p = [self rdna4V4PipelineForLocal:local multiRegion:multiRegion tgLengths:tgLengths tgCount:tgCount];
    if (p == VK_NULL_HANDLE) return NO;
    id<NSCopying> k = gm_v4_compute_variant_key(sp, _mode, local, multiRegion, tgLengths, tgCount, 0ull, 0ull, NO);
    BOOL ok = NO;
    [_lock lock];
    if (!_pm4Variants) _pm4Variants = [NSMutableDictionary dictionary];
    id cached = _pm4Variants[k];
    if (!cached) {
        radv_darwin_compute_pm4_v1 info;
        if (gm_hotpath_export_compute_pm4(&RDNA4R.hotpathRouter, p, &info, NULL)) {
            cached = [NSData dataWithBytes:&info length:sizeof(info)];
        } else {
            cached = [NSNull null];
        }
        _pm4Variants[k] = cached;
    }
    if ([cached isKindOfClass:NSData.class] && [(NSData *)cached length] == sizeof(*outInfo)) {
        memcpy(outInfo, [(NSData *)cached bytes], sizeof(*outInfo));
        ok = YES;
    }
    [_lock unlock];
    return ok;
}
- (BOOL)rdna4TraceExtent:(const uint32_t *)grid local:(const uint32_t *)local exact:(BOOL)exact extent:(uint32_t *)extent {
    return _tracePipeline && rdna4rtr_trace_extent(&RDNA4R.traceProperties, &RDNA4R.traceLimits, grid, local, exact, extent);
}
- (BOOL)rdna4TraceUsesIFT { return _traceUsesIFT; }
- (VkPipeline)pipelineForLocal:(const uint32_t *)l {
    return [self pipelineForLocal:l indirect:NO];
}
- (VkPipeline)pipelineForLocal:(const uint32_t *)l indirect:(BOOL)indirect {
    return [self pipelineForLocal:l indirect:indirect threadgroupBytes:0];
}
- (VkPipeline)pipelineForLocal:(const uint32_t *)l indirect:(BOOL)indirect threadgroupBytes:(NSUInteger)bytes {
    if (!bytes) return [self pipelineForLocal:l indirect:indirect threadgroupElems:NULL elemCount:0];
    uint32_t tg = bytes > UINT32_MAX ? UINT32_MAX : (uint32_t)bytes;
    return [self rdna4V4PipelineForLocal:l multiRegion:NO tgLengths:&tg tgCount:1u];
}
- (VkPipeline)pipelineForLocal:(const uint32_t *)l indirect:(BOOL)indirect threadgroupElems:(const uint32_t *)elems elemCount:(uint32_t)elemCount {
    (void)indirect;
    return [self rdna4V4PipelineForLocal:l multiRegion:NO tgLengths:elems tgCount:elemCount];
}
- (void)rdna4DestroyICBGPUState {
    if (RDNA4R.ok) {
        for (NSValue *v in _icbVariants.allValues) vkDestroyPipeline(RDNA4R.dev, (VkPipeline)v.pointerValue, NULL);
        if (_icbSm) vkDestroyShaderModule(RDNA4R.dev, _icbSm, NULL);
        if (_icbPl) vkDestroyPipelineLayout(RDNA4R.dev, _icbPl, NULL);
        if (_icbDsl) vkDestroyDescriptorSetLayout(RDNA4R.dev, _icbDsl, NULL);
    }
    [_icbVariants removeAllObjects];
    _icbSm = VK_NULL_HANDLE;
    _icbPl = VK_NULL_HANDLE;
    _icbDsl = VK_NULL_HANDLE;
    free(_icbPb); _icbPb = NULL; _icbNpb = 0;
    _icbSpv = nil;
    memset(&_icbV4Plan, 0, sizeof(_icbV4Plan));
    _icbUsesV4Slots = NO;
    _icbGpuReady = NO;
    _icbAllowFallback = NO;
    _icbFoldsGroups = NO;
}
- (BOOL)rdna4PrepareICBGPUVariant:(NSError **)err {
    [_lock lock];
    if (_icbGpuReady) { [_lock unlock]; return YES; }
    if (!_icb || _noop || !_spv || !_isV4) {
        [_lock unlock];
        if (err) *err = rdna4_err(49, @"compute pipeline does not support GPU indirect command buffers");
        return NO;
    }
    if (!RDNA4R.bufferAddress) {
        [_lock unlock];
        if (err) *err = rdna4_err(49, @"GPU compute indirect command buffers require Vulkan bufferDeviceAddress");
        return NO;
    }
    BOOL ok = NO;
    uint32_t *loweredWords = NULL;
    size_t loweredCount = 0u;
    do {
        NSData *srcSpv = _spv;
        rdna4x_v4_bind_plan_t plan = _v4Plan;
        if (plan.nset0 != 0u) {
            if (!_icbFn) {
                if (err) *err = rdna4_err(49, @"GPU compute ICB pipeline missing MTLFunction for wide-buffer lowering");
                break;
            }
            NSData *wideSpv = nil, *wideMeta = nil;
            if (!rdna4x_v4_translate_compute_wide(_icbFn, _icbLk, &wideSpv, &wideMeta, err) ||
                !wideSpv.length || !wideMeta.length) {
                if (err && !*err) *err = rdna4_err(42, @"GPU compute ICB wide-buffer translation failed");
                break;
            }
            char perr[256] = "";
            if (rdna4x_v4_bind_plan_parse((const char *)wideMeta.bytes, wideMeta.length, &plan, perr, sizeof perr) != 0) {
                if (err) *err = rdna4_err(62, [NSString stringWithFormat:@"GPU compute ICB wide bind_plan parse failed: %s",
                                               perr[0] ? perr : "invalid"]);
                break;
            }
            srcSpv = wideSpv;
        }
        if (plan.nset0 != 0u) {
            if (err) *err = rdna4_err(49, @"GPU compute ICB shader still requires Set-0 descriptors after wide-buffer lowering");
            break;
        }
        const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&plan, RDNA4X_V4_STAGE_KERNEL);
        if (!sp) {
            if (err) *err = rdna4_err(64, @"GPU compute ICB bind_plan lacks kernel stage");
            break;
        }
        if (sp->argument_table_size != 0u ||
            plan.push_range_offset + plan.push_range_size > RDNA4X_V4_MAX_PUSH_BYTES) {
            if (err) *err = rdna4_err(49, @"GPU compute ICB shader exceeds 256-byte push block");
            break;
        }
        if (srcSpv.length < 20u || (srcSpv.length & 3u) != 0u) {
            if (err) *err = rdna4_err(42, @"GPU compute ICB source SPIR-V is malformed");
            break;
        }
        char why[256] = "";
        int folds = 0;
        const BOOL wantFold = gm_indirect_fold_env_enabled(garnet_getenv("GARNET_INDIRECT_FOLD"));
        if (rdna4s_icb_v4_compute_lower((const uint32_t *)srcSpv.bytes, srcSpv.length / 4u,
                                        &loweredWords, &loweredCount, wantFold ? &folds : NULL,
                                        why, sizeof why) != 0 ||
            !loweredWords || loweredCount < 5u) {
            if (err) *err = rdna4_err(42, [NSString stringWithFormat:@"GPU compute ICB ABI v4 SPIR-V lowering failed: %s",
                                           why[0] ? why : "unknown"]);
            break;
        }
        VkShaderModule sm = rdna4_spv_module(loweredWords, loweredCount * sizeof(uint32_t), "icb-compute-v4", err);
        if (!sm) break;
        _icbSm = sm;

        VkDescriptorSetLayoutBinding bnd[2] = {
            {
                .binding = RDNA4_ICB_TABLE_BINDING,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
                .descriptorCount = 1u,
                .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            },
            {
                .binding = RDNA4_ICB_V4_META_BINDING,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
                .descriptorCount = 1u,
                .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            },
        };
        VkDescriptorSetLayoutCreateInfo dci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 2u,
            .pBindings = bnd,
        };
        VkResult dr = vkCreateDescriptorSetLayout(RDNA4R.dev, &dci, NULL, &_icbDsl);
        if (dr != VK_SUCCESS) {
            if (err) *err = rdna4_err(50, [NSString stringWithFormat:@"vkCreateDescriptorSetLayout(icb compute v4) = %d", dr]);
            break;
        }
        VkDescriptorSetLayout sets[2] = { _icbDsl, plan.uses_bindless_heap ? rdna4_v4_bindless_layout() : VK_NULL_HANDLE };
        const uint32_t nsets = (plan.uses_bindless_heap && sets[1] != VK_NULL_HANDLE) ? 2u : 1u;
        VkPipelineLayoutCreateInfo plc = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = nsets,
            .pSetLayouts = sets,
            .pushConstantRangeCount = 0u,
            .pPushConstantRanges = NULL,
        };
        VkResult pr = vkCreatePipelineLayout(RDNA4R.dev, &plc, NULL, &_icbPl);
        if (pr != VK_SUCCESS) {
            if (err) *err = rdna4_err(46, [NSString stringWithFormat:@"vkCreatePipelineLayout(icb compute v4) = %d", pr]);
            break;
        }
        int allowFallback = 0;
        rdna4s_icb_compute_inspect((const uint32_t *)srcSpv.bytes, srcSpv.length / 4u, NULL, &allowFallback);
        _icbAllowFallback = allowFallback ? YES : NO;
        _icbFoldsGroups = folds ? YES : NO;
        if (wantFold && !folds)
            RDNA4LOG_WARN("GPU compute ICB kernel cannot run more than 65535 threadgroups in Y or Z");
        _icbSpv = [NSData dataWithBytes:loweredWords length:loweredCount * sizeof(uint32_t)];
        if (!_icbSpv) {
            if (err) *err = rdna4_err(49, @"out of memory copying lowered compute ICB SPIR-V");
            break;
        }
        _icbV4Plan = plan;
        _icbUsesV4Slots = YES;
        _icbGpuReady = YES;
        ok = YES;
    } while (0);
    free(loweredWords);
    if (!ok) [self rdna4DestroyICBGPUState];
    [_lock unlock];
    return ok;
}
- (VkPipeline)icbPipelineForLocal:(const uint32_t *)l {
    if (!l) return VK_NULL_HANDLE;
    rdna4dc_caps caps = rdna4_device_caps();
    if (!rdna4dc_workgroup_ok(&caps, l[0], l[1], l[2])) return VK_NULL_HANDLE;
    if (!_mode && (l[0] != _local[0] || l[1] != _local[1] || l[2] != _local[2])) return VK_NULL_HANDLE;
    uint64_t key = _mode ? ((uint64_t)l[0] | ((uint64_t)l[1] << 20) | ((uint64_t)l[2] << 40)) : 0ull;
    [_lock lock];
    if (!_icbGpuReady || !_icbSm || !_icbPl || !_icbUsesV4Slots) {
        [_lock unlock];
        return VK_NULL_HANDLE;
    }
    NSValue *v = _icbVariants[@(key)];
    if (!v) {
        const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&_icbV4Plan, RDNA4X_V4_STAGE_KERNEL);
        if (!sp) { [_lock unlock]; return VK_NULL_HANDLE; }
        rdna4x_v4_spec_ctx_t sctx;
        memset(&sctx, 0, sizeof sctx);
        sctx.local_xyz[0] = l[0]; sctx.local_xyz[1] = l[1]; sctx.local_xyz[2] = l[2];
        /* Enable multi_region so threads_per_grid reads exact active_threads from DISPATCH_REGION. */
        sctx.multi_region = 1;
        VkSpecializationMapEntry entries[RDNA4X_V4_MAX_SPEC];
        uint32_t vals[RDNA4X_V4_MAX_SPEC];
        VkSpecializationInfo si;
        if (rdna4x_v4_build_vk_spec(sp, &sctx, entries, vals, &si) != 0) {
            [_lock unlock];
            return VK_NULL_HANDLE;
        }
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sgCi;
        VkPipelineShaderStageCreateFlags stageFlags = 0u;
        int chainSg = 0;
        rdna4x_v4_compute_subgroup_config(
            sp->required_subgroup_size,
            sp->require_full_subgroups != 0u ? 1 : 0,
            sp->allow_varying_subgroup_size != 0u ? 1 : 0,
            RDNA4R.subgroupSizeControl ? 1 : 0,
            RDNA4R.computeFullSubgroups ? 1 : 0,
            RDNA4R.minSubgroupSize, RDNA4R.maxSubgroupSize,
            l, &sgCi, &stageFlags, &chainSg);

        rdna4x_v4_pipeline_flags2_t flags2;
        const void *pipeNext = NULL;
#ifdef VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_EXT
        if (RDNA4R.dgcOn && RDNA4R.dgcComputeIesOn) {
            memset(&flags2, 0, sizeof(flags2));
            flags2.sType = (VkStructureType)RDNA4X_VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO;
            flags2.flags = (uint64_t)VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_EXT;
            pipeNext = &flags2;
        }
#else
        (void)flags2;
#endif
        const char *entryName = sp->entry[0] ? sp->entry : _ep;
        VkComputePipelineCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = pipeNext,
            .layout = _icbPl,
            .stage = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = chainSg ? &sgCi : NULL,
                .flags = stageFlags,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = _icbSm,
                .pName = entryName,
                .pSpecializationInfo = si.mapEntryCount ? &si : NULL,
            },
        };
        VkPipeline p = VK_NULL_HANDLE;
        VkResult r = rdna4_create_compute_pipeline_guarded(RDNA4R.dev, RDNA4R.pc, &ci, _icbSpv.length, &p);
        if (r != VK_SUCCESS) {
            RDNA4LOG_ERR("icb compute v4 vkCreateComputePipelines(local %u,%u,%u) = %d", l[0], l[1], l[2], (int)r);
        } else {
            v = [NSValue valueWithPointer:(void *)p];
            _icbVariants[@(key)] = v;
        }
    }
    [_lock unlock];
    return v ? (VkPipeline)v.pointerValue : VK_NULL_HANDLE;
}
- (void)dealloc {
    [self rdna4DestroyICBGPUState];
    if (RDNA4R.ok) {
        if (_isV4) {
            for (uint32_t i = 0; i < _v4Plan.nconstexpr && i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; i++) {
                rdna4_v4_release_constexpr_sampler(_v4ConstexprIdx[i], _v4ConstexprSamps[i]);
                _v4ConstexprIdx[i] = 0u;
                _v4ConstexprSamps[i] = VK_NULL_HANDLE;
            }
        }
        if (_tracePipeline) vkDestroyPipeline(RDNA4R.dev, _tracePipeline, NULL);
        if (_traceLayout) vkDestroyPipelineLayout(RDNA4R.dev, _traceLayout, NULL);
        if (_traceDsl) vkDestroyDescriptorSetLayout(RDNA4R.dev, _traceDsl, NULL);
        for (NSValue *v in _ownedVariants) vkDestroyPipeline(RDNA4R.dev, (VkPipeline)v.pointerValue, NULL);
        if (_pl) vkDestroyPipelineLayout(RDNA4R.dev, _pl, NULL);
        if (_dsl) {
            gm_v4_desc_buf_layout_forget(_dsl);
            vkDestroyDescriptorSetLayout(RDNA4R.dev, _dsl, NULL);
        }
        if (_emptySet) vkDestroyDescriptorSetLayout(RDNA4R.dev, _emptySet, NULL);
        rdna4_argument_tables_destroy(&_argumentTables);
        for (NSValue *v in _owned) rdna4_destroy_sampler((VkSampler)v.pointerValue, NULL);
        if (_storageAlphaModule && _storageAlphaModule != _sm) vkDestroyShaderModule(RDNA4R.dev, _storageAlphaModule, NULL);
        if (_sm) vkDestroyShaderModule(RDNA4R.dev, _sm, NULL);
    }
    [self rdna4CleanupPartialLocked];
    for (NSValue *e in _sharedPipeEntries) {
        gm_comp_pipe_entry_release((gm_comp_pipe_entry_t *)e.pointerValue, RDNA4R.ok ? true : false);
    }
    [_sharedPipeEntries removeAllObjects];
    [_ownedVariants removeAllObjects];
    [_v5Variants removeAllObjects];
    _v5Variants = nil;
    _foldedPlain = nil;
    rdna4_argument_scan_reflection_plan_destroy(&_scan);
    rdna4vft_refl_destroy(&_vft);
    rdna4rtr_refl_destroy(&_rt);
    free(_pb);
    uintptr_t rp = rdna4hs_load(&_realp); if (rp) CFRelease((CFTypeRef)rp);
}
RDNA4_DNR(RDNA4ComputePipelineState)
- (VkPipeline)vkPipeline { return [self pipelineForLocal:_local]; }
- (VkPipelineLayout)vkLayout { return _pl; }
- (VkPipelineLayout)layout { return _pl; } - (VkDescriptorSetLayout)dsl { return _dsl; } - (const RDNA4PB *)pb { return _pb; } - (uint32_t)npb { return _npb; }
- (uint64_t)rdna4ICBToken { return _icbToken; }
- (BOOL)rdna4ICBAllowFallback { return _icbAllowFallback; }
- (BOOL)rdna4ICBFoldsGroups { return _icbFoldsGroups; }
- (VkPipelineLayout)icbLayout { return _icbPl; }
- (VkDescriptorSetLayout)icbDsl { return _icbDsl; }
- (const RDNA4PB *)icbPb { return _icbPb; }
- (uint32_t)icbNpb { return _icbNpb; }
- (BOOL)rdna4ICBUsesV4Slots { return _icbUsesV4Slots; }
- (const rdna4x_v4_bind_plan_t *)rdna4ICBV4Plan { return &_icbV4Plan; }
- (uint32_t)rdna4CopyCompiledLocals:(uint32_t (*)[3])outLocals maxCount:(uint32_t)maxCount {
    if (!outLocals || !maxCount) return 0u;
    [_lock lock];
    uint32_t n = _nCompiledLocals < maxCount ? _nCompiledLocals : maxCount;
    for (uint32_t i = 0; i < n; i++) {
        outLocals[i][0] = _compiledLocals[i][0];
        outLocals[i][1] = _compiledLocals[i][1];
        outLocals[i][2] = _compiledLocals[i][2];
    }
    [_lock unlock];
    return n;
}
- (const RDNA4ArgumentTables *)argumentTables { return &_argumentTables; }
- (BOOL)pushDesc { return _pushDesc; }
- (const rdna4_argument_scan_reflection_plan *)scanPlan { return &_scan; }
- (BOOL)rdna4HasAddressRegistry { return _hasAddressRegistry; }
- (BOOL)rdna4IsV4 { return _isV4; }
- (BOOL)rdna4IsTensorMatrix { return _tensorMatrix; }
- (NSString *)rdna4MatmulPath { return _wmmaFastPath ? @"wmma" : (_tensorMatrix ? @"v010" : @"canon"); }
- (const rdna4x_v4_bind_plan_t *)rdna4V4Plan { return &_v4Plan; }
- (const uint32_t *)rdna4V4ConstexprIndices { return _v4ConstexprIdx; }
- (RDNA4LogDictionary *)rdna4V4LogDict { return _v4LogDict; }
- (const garnet_mps_wmma_kernel_info_t *)rdna4MpsWmmaInfo { return &_mpsWmma; }
- (const gm_mlx_wmma_kernel_info_t *)rdna4MlxWmmaInfo { return &_mlxWmma; }
- (uint32_t)pcSize { return _pcSize; }
- (uint32_t)pcOffset { return _pcOff; }
- (int)mode { return _mode; }
- (const uint32_t *)nominalLocal { return _local; }
- (void)rdna4SetReflection:(MTLComputePipelineReflection *)reflection {
    [_lock lock];
    if (!_reflection) _reflection = reflection;
    [_lock unlock];
}
- (id)reflection {
    [_lock lock];
    id r = _reflection;
    [_lock unlock];
    return r;
}
- (NSUInteger)maxTotalThreadsPerThreadgroup {
    return _maxThreadsPerThreadgroup ?: rdna4_device_caps().invocations;
}
- (void)setLabel:(NSString *)labelText { _lbl = [labelText copy]; }
- (NSString *)label { return _lbl; }
- (id)device { return _dev; }
- (NSUInteger)threadExecutionWidth {
    if (_isV4) {
        const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_KERNEL);
        if (sp && sp->required_subgroup_size != 0u && RDNA4R.subgroupSizeControl &&
            RDNA4R.minSubgroupSize != 0u &&
            sp->required_subgroup_size >= RDNA4R.minSubgroupSize &&
            sp->required_subgroup_size <= RDNA4R.maxSubgroupSize) {
            return (NSUInteger)sp->required_subgroup_size;
        }
    }
    if (_tensorMatrix) return 32;
    if (_usesSubgroup && RDNA4R.subgroupSizeControl &&
        RDNA4R.minSubgroupSize != 0u && RDNA4R.minSubgroupSize <= 32u && RDNA4R.maxSubgroupSize >= 32u) {
        return 32;
    }
    rdna4dc_caps caps = rdna4_device_caps();
    return rdna4dc_thread_execution_width(&caps);
}
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d { (void)d; return 0; }
- (BOOL)supportIndirectCommandBuffers { return _icb; }
- (const rdna4rtr_as_reflection_t *)rdna4RtAsRefl { return &_rt.as; }
- (const rdna4rtr_ift_reflection_t *)rdna4RtIftRefl { return &_rt.ift; }
- (id<MTLFunctionHandle>)functionHandleWithBinaryFunction:(id)binaryFunction {
    RDNA4ComputePipelineState *real = [self rdna4Real];
    if (real) return [real functionHandleWithBinaryFunction:binaryFunction];
    SEL sel = sel_registerName("rdna4Function");
    if (!binaryFunction || ![binaryFunction respondsToSelector:sel]) return nil;
    id<MTLFunction> fn = ((id<MTLFunction> (*)(id, SEL))objc_msgSend)(binaryFunction, sel);
    return fn ? [self functionHandleWithFunction:fn] : nil;
}
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function {
    RDNA4ComputePipelineState *real = [self rdna4Real];
    if (real) return [real functionHandleWithFunction:function];
    if (function && [function respondsToSelector:@selector(functionType)] &&
        [function functionType] == MTLFunctionTypeIntersection)
        return rdna4_rt_pipeline_function_handle(self, _dev, _iftOwnerToken, &_rt.ift, function, 0);
    return rdna4_vft_pipeline_handle(self, _dev, _vftOwnerToken, &_vft, function, 0);
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor {
    RDNA4ComputePipelineState *real = [self rdna4Real];
    if (real) return [real newVisibleFunctionTableWithDescriptor:descriptor];
    return rdna4_vft_pipeline_new_table(self, _dev, _vftOwnerToken, &_vft, descriptor, 0);
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor {
    RDNA4ComputePipelineState *real = [self rdna4Real];
    if (real) return [real newIntersectionFunctionTableWithDescriptor:descriptor];
    return rdna4_rt_pipeline_new_ift(self, _dev, _iftOwnerToken, &_rt.ift, descriptor, 0);
}
- (uint64_t)uniqueIdentifier { return rdna4_resource_uid(&_uid); }
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 130000
- (MTLResourceID)gpuResourceID API_AVAILABLE(macos(13.0)) {
    MTLResourceID identifier;
    identifier._impl = _icbToken ? _icbToken : self.uniqueIdentifier;
    return identifier;
}
#endif
- (BOOL)rdna4IsTilePipeline { return _isTile; }
- (const rdna4x_v5_runtime_facts_t *)rdna4V5Facts { return &_v5Facts; }
- (RDNA4ComputePipelineState *)rdna4FoldedPlainVariant {
    const uint8_t state = atomic_load_explicit(&_foldedPlainState, memory_order_acquire);
    if (state != 0u) return state == 1u ? _foldedPlain : self;
    static const char kJson[] = "{\"folded_groups\":true}";
    RDNA4ComputePipelineState *v = [self rdna4V5VariantForJson:[NSData dataWithBytes:kJson length:sizeof(kJson) - 1u]];
    [_lock lock];
    if (atomic_load_explicit(&_foldedPlainState, memory_order_relaxed) == 0u) {
        if (v != self) _foldedPlain = v;
        atomic_store_explicit(&_foldedPlainState, v != self ? 1u : 2u, memory_order_release);
    }
    [_lock unlock];
    return v;
}
- (RDNA4ComputePipelineState *)rdna4V5VariantForJson:(NSData *)variantJson {
    if (!variantJson.length || !_ptgFn || !_dev) return self;
    NSString *key = [[NSString alloc] initWithData:variantJson encoding:NSUTF8StringEncoding];
    if (!key.length) return self;
    [_lock lock];
    if (!_v5Variants) _v5Variants = [NSMutableDictionary dictionary];
    id known = _v5Variants[key];
    RDNA4ComputePipelineState *hit = known == NSNull.null ? nil : known;
    if (!known) {
        NSData *vSpv = nil, *vMetaData = nil;
        NSDictionary *vMetaDict = nil;
        NSError *ve = nil;
        const BOOL xok = _isTile
            ? rdna4x_v5_translate_tile_pipeline(_compDesc, _ptgFn, _ptgLk, variantJson, &vSpv, &vMetaData, &ve)
            : rdna4x_v5_translate_compute_variant(_ptgFn, _ptgLk, _compDesc, 0u, variantJson,
                                                  &vSpv, &vMetaData, &vMetaDict, &ve);
        if (xok && vSpv.length) {
            hit = [[RDNA4ComputePipelineState alloc] initWithDevice:_dev
                                                           function:_ptgFn
                                                                spv:vSpv
                                                           metaData:vMetaData
                                                               meta:vMetaDict
                                                              fname:_lbl
                                                              error:&ve];
            if (hit) {
                hit->_isTile = _isTile;
                hit->_tileSampleCount = _tileSampleCount;
                hit->_compDesc = _compDesc;
                _v5Variants[key] = hit;
            }
        }
        if (!hit) _v5Variants[key] = NSNull.null; /* a refusal is final; do not translate per dispatch */
        if (!hit && ve) {
            RDNA4LOG_WARN("v5 compute/tile variant compilation skipped (%s): %s",
                          key.UTF8String ?: "", ve.localizedDescription.UTF8String ?: "refused");
        }
    }
    [_lock unlock];
    return hit ?: self;
}
@end

GARNET_INTERNAL id rdna4_tile_device_new_pipeline(id dev, id desc, NSUInteger options,
                                                  MTLRenderPipelineReflection **refl, NSError **error) {
    if (error) *error = nil;
    if (refl) *refl = nil;
    NSError *e = nil;
    RDNA4ComputePipelineState *p = [[RDNA4ComputePipelineState alloc]
        initWithDevice:dev tileDescriptor:desc options:options error:&e];
    if (!p) {
        if (e) RDNA4LOG_ERR("tile pipeline creation failed: %s", e.localizedDescription.UTF8String);
        if (error) *error = [e copy];
        return nil;
    }
    return p;
}

GARNET_INTERNAL void rdna4_tile_device_new_pipeline_async(id dev, id desc, NSUInteger options,
                                                          void (^handler)(id, id, NSError *)) {
    if (!handler) return;
    id saved = [desc respondsToSelector:@selector(copy)] ? [desc copy] : desc;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool {
        NSError *e = nil;
        MTLRenderPipelineReflection *r = nil;
        id p = rdna4_tile_device_new_pipeline(dev, saved, options, &r, &e);
        handler(p, r, e);
    }});
}

#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
GARNET_INTERNAL id rdna4_ba_compile_compute_state(id dev, id fn, NSData *spv, NSDictionary *meta, NSString *fname, NSError **err) {
    return [[RDNA4ComputePipelineState alloc] initWithDevice:dev function:fn spv:spv meta:meta fname:fname error:err];
}
#endif

