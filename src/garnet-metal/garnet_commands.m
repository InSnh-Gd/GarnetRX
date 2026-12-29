/*
 * garnet_commands.m - Production RDNA4CommandQueue, RDNA4CommandSegment,
 * RDNA4TimelineWaitEntry, and cross-queue fence/event synchronization helpers
 * over core/gm_command_sched.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_resources_internal.h"
#include <time.h>

GARNET_INTERNAL_EXTERN VkResult rdna4_drain_queue_bounded(VkQueue q, int queueKind, uint64_t budgetNs);

static pthread_mutex_t g_dpPoolMu = PTHREAD_MUTEX_INITIALIZER;
static garnet_vkpool_t g_dpPool = { .cap = 32u };
static pthread_mutex_t g_fencePoolMu = PTHREAD_MUTEX_INITIALIZER;
static garnet_vkpool_t g_fencePool = { .cap = GARNET_VKPOOL_FENCE_CAP };

static VkDescriptorPool gm_dp_create_raw(void) {
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_descriptor_pool) return VK_NULL_HANDLE;
    VkDescriptorPoolSize sizes[10] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 512u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 128u },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 512u },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 128u },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 128u },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 128u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 64u },
        { VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 64u },
        { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 32u },
        { VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 32u },
    };
    const uint32_t sizeCount = RDNA4R.accelStruct ? 10u : 9u;
    VkDescriptorPoolCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 256u,
        .poolSizeCount = sizeCount,
        .pPoolSizes = sizes,
    };
    VkDescriptorPool p = VK_NULL_HANDLE;
    if (RDNA4R.coreDev.vk.create_descriptor_pool(RDNA4R.dev, &ci, NULL, &p) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return p;
}

GARNET_INTERNAL VkDescriptorPool rdna4_dp_take(void) {
    if (!RDNA4R.ok) return VK_NULL_HANDLE;
    pthread_mutex_lock(&g_dpPoolMu);
    VkDescriptorPool dp = (VkDescriptorPool)(uintptr_t)garnet_vkpool_pop(&g_dpPool);
    pthread_mutex_unlock(&g_dpPoolMu);
    if (dp != VK_NULL_HANDLE) return dp;
    return gm_dp_create_raw();
}

GARNET_INTERNAL void rdna4_dp_give(VkDescriptorPool dp) {
    if (dp == VK_NULL_HANDLE || !RDNA4R.ok) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!gm_vk_is_quarantined(&RDNA4R.coreDev) && vk->reset_descriptor_pool &&
        vk->reset_descriptor_pool(RDNA4R.dev, dp, 0u) == VK_SUCCESS) {
        pthread_mutex_lock(&g_dpPoolMu);
        int kept = garnet_vkpool_push(&g_dpPool, (uint64_t)(uintptr_t)dp);
        pthread_mutex_unlock(&g_dpPoolMu);
        if (kept) return;
    }
    if (vk->destroy_descriptor_pool) {
        vk->destroy_descriptor_pool(RDNA4R.dev, dp, NULL);
    }
}

GARNET_INTERNAL void rdna4_dp_prewarm(unsigned depth) {
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_descriptor_pool) return;
    if (depth == 0u) depth = 1u;
    if (depth > 8u) depth = 8u;
    for (unsigned i = 0u; i < depth; ++i) {
        VkDescriptorPool dp = gm_dp_create_raw();
        if (dp != VK_NULL_HANDLE) {
            rdna4_dp_give(dp);
        }
    }
    /* Pre-warm common WindowServer render pass formats. */
    static const VkFormat wsFmts[] = {
        VK_FORMAT_B8G8R8A8_UNORM,
        VK_FORMAT_R16G16B16A16_SFLOAT,
    };
    for (unsigned i = 0u; i < 2u; ++i) {
        VkRenderPass rp = rdna4_mk_rp(&wsFmts[i], 1u, VK_FORMAT_UNDEFINED, 1u);
        if (rp != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_render_pass) {
            RDNA4R.coreDev.vk.destroy_render_pass(RDNA4R.dev, rp, NULL);
        }
    }
}

GARNET_INTERNAL uint64_t rdna4_mtl_fence_take(RDNA4Fence *f) {
    return f ? atomic_load_explicit(&f->_serial, memory_order_acquire) : 0ull;
}

GARNET_INTERNAL VkResult rdna4_fence_take(VkFence *out) {
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    *out = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_fence) return VK_ERROR_DEVICE_LOST;
    pthread_mutex_lock(&g_fencePoolMu);
    VkFence cached = (VkFence)(uintptr_t)garnet_vkpool_pop(&g_fencePool);
    pthread_mutex_unlock(&g_fencePoolMu);
    if (cached != VK_NULL_HANDLE) {
        *out = cached;
        return VK_SUCCESS;
    }
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    return RDNA4R.coreDev.vk.create_fence(RDNA4R.dev, &fci, NULL, out);
}

GARNET_INTERNAL void rdna4_fence_give(VkFence f) {
    if (f == VK_NULL_HANDLE || !RDNA4R.ok) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!gm_vk_is_quarantined(&RDNA4R.coreDev) && vk->reset_fences &&
        vk->reset_fences(RDNA4R.dev, 1u, &f) == VK_SUCCESS) {
        pthread_mutex_lock(&g_fencePoolMu);
        int kept = garnet_vkpool_push(&g_fencePool, (uint64_t)(uintptr_t)f);
        pthread_mutex_unlock(&g_fencePoolMu);
        if (kept) return;
    }
    if (vk->destroy_fence) {
        vk->destroy_fence(RDNA4R.dev, f, NULL);
    }
}

GARNET_INTERNAL BOOL rdna4_fence_wait_serial(uint64_t serial, uint64_t timeoutNs) {
    if (!serial) return YES;
    uint64_t start = rdna4_now();
    for (;;) {
        rdna4_mem_zero_poll();
        if (atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire) >= serial)
            return YES;
        if (gm_vk_is_quarantined(&RDNA4R.coreDev)) return NO;
        uint64_t elapsed = rdna4_now() - start;
        if (timeoutNs == 0ull || elapsed >= timeoutNs) return NO;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = (elapsed < 2000000ull) ? 50000L : 250000L };
        nanosleep(&ts, NULL);
    }
}

GARNET_INTERNAL BOOL rdna4_res_is_complete(gm_res_sync_t *s) {
    if (!s) return YES;
    uint64_t done = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    if (gm_res_sync_is_complete(s, done)) return YES;
    if (atomic_load_explicit(&s->encode_use_count, memory_order_acquire) != 0u) return NO;
    rdna4_mem_zero_poll();
    done = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    return gm_res_sync_is_complete(s, done) ? YES : NO;
}

GARNET_INTERNAL BOOL rdna4_res_is_write_complete(gm_res_sync_t *s) {
    if (!s) return YES;
    uint64_t done = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    if (gm_res_sync_is_write_complete(s, done)) return YES;
    if (atomic_load_explicit(&s->encode_write_count, memory_order_acquire) != 0u) return NO;
    rdna4_mem_zero_poll();
    done = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    return gm_res_sync_is_write_complete(s, done) ? YES : NO;
}

GARNET_INTERNAL void rdna4_res_wait_until_complete(gm_res_sync_t *s) {
    if (!s) return;
    if (gm_res_sync_has_pending_submit(s)) {
        const uint64_t start = rdna4_now();
        while (gm_res_sync_has_pending_submit(s)) {
            if (gm_vk_is_quarantined(&RDNA4R.coreDev)) return;
            const uint64_t elapsed = rdna4_now() - start;
            if (elapsed >= UINT64_C(5000000000)) break;
            struct timespec ts = { .tv_sec = 0, .tv_nsec = (elapsed < 2000000ull) ? 50000L : 250000L };
            nanosleep(&ts, NULL);
        }
    }
    uint64_t done = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    uint64_t need = gm_res_sync_wait_serial(s, done);
    if (need != 0ull) {
        (void)rdna4_fence_wait_serial(need, UINT64_C(5000000000));
    }
}

GARNET_INTERNAL void rdna4_fence_close(uint64_t serial) {
    if (serial) gm_memory_pool_complete_serial(&RDNA4P.core, serial);
}

static const void *const kRDNA4EventTimelineKey = &kRDNA4EventTimelineKey;

static pthread_once_t g_sharedEventTlEnvOnce = PTHREAD_ONCE_INIT;
static BOOL           g_sharedEventTlEnabled = YES;

static void gm_shared_event_tl_env_init(void) {
    const char *e = garnet_getenv("GARNET_NO_SHARED_EVENT_TIMELINE");
    g_sharedEventTlEnabled = (e && e[0] == '1' && e[1] == '\0') ? NO : YES;
}

GARNET_INTERNAL BOOL rdna4_shared_event_timeline_enabled(void) {
    pthread_once(&g_sharedEventTlEnvOnce, gm_shared_event_tl_env_init);
    return g_sharedEventTlEnabled;
}

@interface RDNA4EventTimelineBox : NSObject {
@public
    uint32_t _handle;
    uint64_t _exportToken;
    VkSemaphore _vkSem;
    BOOL _isShared;
    BOOL _vkImportFailed;
    _Atomic uint64_t _committedGpuSig;
    _Atomic uint64_t _submittedGpuSig;
    _Atomic uint64_t _cpuSigVal;
    _Atomic uint64_t _lastObservedVal;
    _Atomic uint32_t _pendingCommits;
}
@end

static void rdna4_event_note_observed_val(RDNA4EventTimelineBox *box, uint64_t val) {
    if (!box || val == 0ull) return;
    uint64_t cur = atomic_load_explicit(&box->_lastObservedVal, memory_order_relaxed);
    while (val > cur &&
           !atomic_compare_exchange_weak_explicit(&box->_lastObservedVal, &cur, val,
                                                  memory_order_release, memory_order_relaxed)) {}
}

@implementation RDNA4EventTimelineBox
- (void)dealloc {
    if (_handle != 0u && RDNA4R.timelineSync.capable) {
        (void)gm_timeline_destroy(&RDNA4R.timelineSync, _handle);
    }
    if (_vkSem != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_semaphore) {
        RDNA4R.coreDev.vk.destroy_semaphore(RDNA4R.dev, _vkSem, NULL);
        _vkSem = VK_NULL_HANDLE;
    }
}
@end

static RDNA4EventTimelineBox *rdna4_event_get_box(id ev) {
    if (!ev) return nil;
    @synchronized (ev) {
        return objc_getAssociatedObject(ev, kRDNA4EventTimelineKey);
    }
}

static uint32_t rdna4_event_ensure_timeline_handle(id ev) {
    if (!ev || !RDNA4R.timelineSync.capable) return 0u;
    @synchronized (ev) {
        RDNA4EventTimelineBox *box = objc_getAssociatedObject(ev, kRDNA4EventTimelineKey);
        if (box && box->_handle != 0u) return box->_handle;
        const BOOL isShared = rdna4_event_is_shared(ev);
        uint64_t cur = isShared ? [(id<MTLSharedEvent>)ev signaledValue] : 0ull;
        uint32_t h = 0u;
        if (!gm_timeline_create(&RDNA4R.timelineSync, cur, true, &h) || h == 0u) return 0u;
        if (!box) {
            box = [RDNA4EventTimelineBox new];
            objc_setAssociatedObject(ev, kRDNA4EventTimelineKey, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        box->_handle = h;
        box->_isShared = isShared;
        return h;
    }
}

static uint64_t rdna4_event_query_timeline_value(id ev) {
    RDNA4EventTimelineBox *box = rdna4_event_get_box(ev);
    if (!box) return 0ull;
    uint64_t qVal = 0ull;
    if (box->_handle != 0u && RDNA4R.timelineSync.capable) {
        if (gm_timeline_query(&RDNA4R.timelineSync, box->_handle, &qVal, NULL)) {
            rdna4_event_note_observed_val(box, qVal);
            return qVal;
        }
    }
    if (box->_vkSem != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.get_semaphore_counter_value) {
        if (RDNA4R.coreDev.vk.get_semaphore_counter_value(RDNA4R.dev, box->_vkSem, &qVal) == VK_SUCCESS) {
            rdna4_event_note_observed_val(box, qVal);
            return qVal;
        }
    }
    return 0ull;
}

/* Returns a Vulkan timeline VkSemaphore backing either a plain MTLEvent or an
 * MTLSharedEvent (imported from its kernel timeline syncobj via
 * radv_import_timeline_syncobj_v1) so GPU-to-GPU chains run without CPU stalls. */
GARNET_INTERNAL VkSemaphore rdna4_event_vk_timeline(id ev) {
    if (!ev || !RDNA4R.ok || !RDNA4R.timelineSync.capable ||
        !RDNA4R.coreDev.feats.timeline_semaphore) {
        return VK_NULL_HANDLE;
    }
    if (rdna4_event_is_shared(ev)) {
        if (!rdna4_shared_event_timeline_enabled() ||
            !RDNA4R.coreDev.vk.radv_import_timeline_syncobj_v1) {
            return VK_NULL_HANDLE;
        }
        @synchronized (ev) {
            RDNA4EventTimelineBox *box = objc_getAssociatedObject(ev, kRDNA4EventTimelineKey);
            if (box && box->_vkSem != VK_NULL_HANDLE) return box->_vkSem;
            if (box && box->_vkImportFailed) return VK_NULL_HANDLE;
            uint32_t h = (box && box->_handle != 0u) ? box->_handle : 0u;
            if (h == 0u) {
                uint64_t cur = [(id<MTLSharedEvent>)ev signaledValue];
                if (!gm_timeline_create(&RDNA4R.timelineSync, cur, true, &h) || h == 0u) {
                    return VK_NULL_HANDLE;
                }
                if (!box) {
                    box = [RDNA4EventTimelineBox new];
                    objc_setAssociatedObject(ev, kRDNA4EventTimelineKey, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                }
                box->_handle = h;
                box->_isShared = YES;
            }
            if (box->_exportToken == 0ull) {
                uint64_t token = 0ull;
                if (!gm_timeline_export(&RDNA4R.timelineSync, h, &token) || token == 0ull) {
                    box->_vkImportFailed = YES;
                    return VK_NULL_HANDLE;
                }
                box->_exportToken = token;
            }
            VkSemaphore sem = VK_NULL_HANDLE;
            if (RDNA4R.coreDev.vk.radv_import_timeline_syncobj_v1(RDNA4R.dev, box->_exportToken, &sem) != 0 ||
                sem == VK_NULL_HANDLE) {
                box->_vkImportFailed = YES;
                return VK_NULL_HANDLE;
            }
            box->_vkSem = sem;
            box->_isShared = YES;
            return sem;
        }
    }
    if (!RDNA4R.coreDev.vk.create_semaphore) return VK_NULL_HANDLE;
    @synchronized (ev) {
        RDNA4EventTimelineBox *box = objc_getAssociatedObject(ev, kRDNA4EventTimelineKey);
        if (box && box->_vkSem != VK_NULL_HANDLE) return box->_vkSem;
        uint64_t cur = rdna4_event_value(ev);
        VkSemaphoreTypeCreateInfo tci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
            .initialValue = cur,
        };
        VkSemaphoreCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = &tci,
        };
        VkSemaphore sem = VK_NULL_HANDLE;
        if (RDNA4R.coreDev.vk.create_semaphore(RDNA4R.dev, &sci, NULL, &sem) != VK_SUCCESS ||
            sem == VK_NULL_HANDLE) {
            return VK_NULL_HANDLE;
        }
        if (!box) {
            box = [RDNA4EventTimelineBox new];
            objc_setAssociatedObject(ev, kRDNA4EventTimelineKey, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        box->_vkSem = sem;
        return sem;
    }
}

typedef struct {
    void     *ev_ref;
    void     *box_ref;
    uint64_t  target_val;
} rdna4_tl_shared_prop_ctx_t;

static void rdna4_tl_shared_prop_cb(void *refcon, int kr, uint64_t val) {
    rdna4_tl_shared_prop_ctx_t *ctx = (rdna4_tl_shared_prop_ctx_t *)refcon;
    if (!ctx) return;
    id ev = (__bridge_transfer id)ctx->ev_ref;
    RDNA4EventTimelineBox *box = (__bridge_transfer RDNA4EventTimelineBox *)ctx->box_ref;
    const uint64_t target = ctx->target_val;
    free(ctx);
    (void)box;
    if (ev && kr == 0) {
        const uint64_t eff = (val >= target) ? val : target;
        if ([(id<MTLSharedEvent>)ev signaledValue] < eff) {
            [(id<MTLSharedEvent>)ev setSignaledValue:eff];
        }
        rdna4_schedule_kick();
    }
}

static dispatch_queue_t gm_tl_waiter_dispatch_queue(void);

GARNET_INTERNAL void rdna4_event_propagate_gpu_signal_async(id ev, uint64_t target) {
    if (!ev || target == 0ull || !rdna4_event_is_shared(ev)) return;
    if ([(id<MTLSharedEvent>)ev signaledValue] >= target) return;
    RDNA4EventTimelineBox *box = rdna4_event_get_box(ev);
    if (!box || box->_handle == 0u || !RDNA4R.timelineSync.capable) return;

    uint64_t roVal = 0ull;
    if (gm_timeline_sync_try_read_ro(&RDNA4R.timelineSync, box->_handle, &roVal) && roVal >= target) {
        atomic_fetch_add_explicit(&RDNA4R.timelineSync.ro_query_hits, 1ull, memory_order_relaxed);
        rdna4_event_note_observed_val(box, roVal);
        if ([(id<MTLSharedEvent>)ev signaledValue] < roVal) {
            [(id<MTLSharedEvent>)ev setSignaledValue:roVal];
        }
        rdna4_schedule_kick();
        return;
    }

    if (RDNA4R.timelineSync.async_capable) {
        rdna4_tl_shared_prop_ctx_t *ctx = (rdna4_tl_shared_prop_ctx_t *)calloc(1u, sizeof(*ctx));
        if (ctx) {
            ctx->ev_ref = (void *)CFBridgingRetain(ev);
            ctx->box_ref = (void *)CFBridgingRetain(box);
            ctx->target_val = target;
            gm_timeline_wait_rc_t arm = gm_timeline_wait_async(
                &RDNA4R.timelineSync, box->_handle, target, rdna4_tl_shared_prop_cb, ctx);
            if (arm == GM_TL_WAIT_ARMED) return;
            id relEv = (__bridge_transfer id)ctx->ev_ref;
            RDNA4EventTimelineBox *relBox = (__bridge_transfer RDNA4EventTimelineBox *)ctx->box_ref;
            free(ctx);
            (void)relBox;
            if (arm == GM_TL_WAIT_SATISFIED && relEv) {
                if ([(id<MTLSharedEvent>)relEv signaledValue] < target) {
                    [(id<MTLSharedEvent>)relEv setSignaledValue:target];
                }
                rdna4_schedule_kick();
                return;
            }
            if (arm == GM_TL_WAIT_POISONED) return;
        }
    }

    dispatch_async(gm_tl_waiter_dispatch_queue(), ^{
        if (gm_timeline_wait_sync(&RDNA4R.timelineSync, box->_handle, target,
                                  UINT64_C(30000000000), NULL) == GM_TL_WAIT_SATISFIED) {
            if ([(id<MTLSharedEvent>)ev signaledValue] < target) {
                [(id<MTLSharedEvent>)ev setSignaledValue:target];
            }
            rdna4_schedule_kick();
        }
    });
}

typedef struct {
    void            *sem_ref;
    _Atomic int      result_kr;
    _Atomic uint32_t refs;
} rdna4_tl_async_waiter_t;

static void rdna4_tl_async_waiter_release(rdna4_tl_async_waiter_t *w) {
    if (!w) return;
    if (atomic_fetch_sub_explicit(&w->refs, 1u, memory_order_acq_rel) == 1u) {
        if (w->sem_ref) {
            (void)CFBridgingRelease(w->sem_ref);
            w->sem_ref = NULL;
        }
        free(w);
    }
}

static void rdna4_tl_async_wake_cb(void *refcon, int kr, uint64_t val) {
    (void)val;
    rdna4_tl_async_waiter_t *w = (rdna4_tl_async_waiter_t *)refcon;
    if (!w) return;
    atomic_store_explicit(&w->result_kr, kr, memory_order_release);
    dispatch_semaphore_t sem = (__bridge dispatch_semaphore_t)w->sem_ref;
    if (sem) dispatch_semaphore_signal(sem);
    rdna4_tl_async_waiter_release(w);
}

static pthread_mutex_t rdna4_event_state_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  rdna4_event_state_cond = PTHREAD_COND_INITIALIZER;
static NSMapTable     *rdna4_plain_event_values = nil;
static NSMapTable     *rdna4_event_failures = nil;

static NSMapTable *rdna4_plain_event_map(void) {
    if (!rdna4_plain_event_values) {
        rdna4_plain_event_values = [NSMapTable
            mapTableWithKeyOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality
                      valueOptions:NSPointerFunctionsStrongMemory];
    }
    return rdna4_plain_event_values;
}

static NSMapTable *rdna4_event_failure_map(void) {
    if (!rdna4_event_failures) {
        rdna4_event_failures = [NSMapTable
            mapTableWithKeyOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality
                      valueOptions:NSPointerFunctionsStrongMemory];
    }
    return rdna4_event_failures;
}

GARNET_INTERNAL void rdna4_schedule_kick(void) {
    pthread_mutex_lock(&rdna4_event_state_mu);
    pthread_cond_broadcast(&rdna4_event_state_cond);
    pthread_mutex_unlock(&rdna4_event_state_mu);
}

GARNET_INTERNAL BOOL rdna4_event_is_shared(id ev) {
    return ev && ([ev conformsToProtocol:@protocol(MTLSharedEvent)] ||
                  ([ev respondsToSelector:@selector(signaledValue)] &&
                   [ev respondsToSelector:@selector(setSignaledValue:)]));
}

GARNET_INTERNAL uint64_t rdna4_event_value(id ev) {
    if (!ev) return 0ull;
    if (rdna4_event_is_shared(ev)) {
        uint64_t v = [(id<MTLSharedEvent>)ev signaledValue];
        uint64_t tl = rdna4_event_query_timeline_value(ev);
        return (tl > v) ? tl : v;
    }
    pthread_mutex_lock(&rdna4_event_state_mu);
    NSNumber *v = [rdna4_plain_event_map() objectForKey:ev];
    uint64_t out = v ? [v unsignedLongLongValue] : 0ull;
    pthread_mutex_unlock(&rdna4_event_state_mu);
    return out;
}

GARNET_INTERNAL void rdna4_event_set_value(id ev, uint64_t val) {
    if (!ev) return;
    if (rdna4_event_is_shared(ev)) {
        uint32_t h = rdna4_event_ensure_timeline_handle(ev);
        if (h != 0u) {
            (void)gm_timeline_signal(&RDNA4R.timelineSync, h, val, NULL);
        }
        RDNA4EventTimelineBox *box = rdna4_event_get_box(ev);
        if (box && box->_vkSem != VK_NULL_HANDLE && RDNA4R.ok &&
            RDNA4R.coreDev.vk.signal_semaphore && RDNA4R.coreDev.vk.get_semaphore_counter_value) {
            uint64_t curVk = 0ull;
            if (RDNA4R.coreDev.vk.get_semaphore_counter_value(RDNA4R.dev, box->_vkSem, &curVk) == VK_SUCCESS &&
                curVk < val) {
                VkSemaphoreSignalInfo ssi = {
                    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                    .semaphore = box->_vkSem,
                    .value = val,
                };
                (void)RDNA4R.coreDev.vk.signal_semaphore(RDNA4R.dev, &ssi);
            }
        }
        if (box) {
            pthread_mutex_lock(&rdna4_event_state_mu);
            uint64_t prevCpu = atomic_load_explicit(&box->_cpuSigVal, memory_order_relaxed);
            if (val > prevCpu) atomic_store_explicit(&box->_cpuSigVal, val, memory_order_release);
            pthread_cond_broadcast(&rdna4_event_state_cond);
            pthread_mutex_unlock(&rdna4_event_state_mu);
        }
        if ([(id<MTLSharedEvent>)ev signaledValue] < val) {
            [(id<MTLSharedEvent>)ev setSignaledValue:val];
        }
    } else {
        pthread_mutex_lock(&rdna4_event_state_mu);
        NSMapTable *values = rdna4_plain_event_map();
        NSNumber *old = [values objectForKey:ev];
        if (!old || [old unsignedLongLongValue] < val) {
            [values setObject:@(val) forKey:ev];
        }
        pthread_cond_broadcast(&rdna4_event_state_cond);
        pthread_mutex_unlock(&rdna4_event_state_mu);
        if (RDNA4R.ok && RDNA4R.coreDev.vk.signal_semaphore && RDNA4R.coreDev.vk.get_semaphore_counter_value) {
            RDNA4EventTimelineBox *box = rdna4_event_get_box(ev);
            if (box && box->_vkSem != VK_NULL_HANDLE) {
                uint64_t curVk = 0ull;
                if (RDNA4R.coreDev.vk.get_semaphore_counter_value(RDNA4R.dev, box->_vkSem, &curVk) == VK_SUCCESS &&
                    curVk < val) {
                    VkSemaphoreSignalInfo ssi = {
                        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                        .semaphore = box->_vkSem,
                        .value = val,
                    };
                    (void)RDNA4R.coreDev.vk.signal_semaphore(RDNA4R.dev, &ssi);
                }
            }
        }
        return;
    }
    rdna4_schedule_kick();
}

GARNET_INTERNAL BOOL rdna4_event_note_gpu_commit(id ev, uint64_t val) {
    if (!ev || val == 0ull || !rdna4_event_is_shared(ev) || !rdna4_shared_event_timeline_enabled()) {
        return NO;
    }
    if (rdna4_event_vk_timeline(ev) == VK_NULL_HANDLE) return NO;
    RDNA4EventTimelineBox *box = rdna4_event_get_box(ev);
    if (!box || box->_vkSem == VK_NULL_HANDLE) return NO;
    pthread_mutex_lock(&rdna4_event_state_mu);
    uint64_t prev = atomic_load_explicit(&box->_committedGpuSig, memory_order_relaxed);
    if (val > prev) atomic_store_explicit(&box->_committedGpuSig, val, memory_order_release);
    atomic_fetch_add_explicit(&box->_pendingCommits, 1u, memory_order_acq_rel);
    pthread_cond_broadcast(&rdna4_event_state_cond);
    pthread_mutex_unlock(&rdna4_event_state_mu);
    return YES;
}

GARNET_INTERNAL void rdna4_event_note_gpu_submit(id ev, uint64_t val, BOOL decPending) {
    if (!ev) return;
    RDNA4EventTimelineBox *box = rdna4_event_get_box(ev);
    if (!box) return;
    pthread_mutex_lock(&rdna4_event_state_mu);
    if (val > 0ull) {
        uint64_t prev = atomic_load_explicit(&box->_submittedGpuSig, memory_order_relaxed);
        if (val > prev) atomic_store_explicit(&box->_submittedGpuSig, val, memory_order_release);
    }
    if (decPending) {
        uint32_t cur = atomic_load_explicit(&box->_pendingCommits, memory_order_relaxed);
        if (cur > 0u) atomic_store_explicit(&box->_pendingCommits, cur - 1u, memory_order_release);
    }
    pthread_cond_broadcast(&rdna4_event_state_cond);
    pthread_mutex_unlock(&rdna4_event_state_mu);
}

GARNET_INTERNAL void rdna4_event_cancel_gpu_commit(id ev) {
    if (!ev) return;
    RDNA4EventTimelineBox *box = rdna4_event_get_box(ev);
    if (!box) return;
    pthread_mutex_lock(&rdna4_event_state_mu);
    uint32_t cur = atomic_load_explicit(&box->_pendingCommits, memory_order_relaxed);
    if (cur > 0u) atomic_store_explicit(&box->_pendingCommits, cur - 1u, memory_order_release);
    pthread_cond_broadcast(&rdna4_event_state_cond);
    pthread_mutex_unlock(&rdna4_event_state_mu);
}

/* Prepares a GPU timeline wait on an MTLSharedEvent ONLY when the target value is
 * already satisfied or has a submitted GPU signal in this process. This guarantees
 * kernel RDNA4N_SEL_SUBMIT_TIMELINE uses hardware WAIT_REG_MEM and never deadlocks
 * the per-session swQueue_ FIFO on consumer-first, CPU-gated, or cross-process waits. */
GARNET_INTERNAL BOOL rdna4_event_prepare_gpu_wait(id ev,
                                                  uint64_t target,
                                                  uint64_t timeoutNs,
                                                  VkSemaphore *outSem,
                                                  BOOL *outAlreadySatisfied) {
    if (outSem) *outSem = VK_NULL_HANDLE;
    if (outAlreadySatisfied) *outAlreadySatisfied = NO;
    if (!ev || target == 0ull) {
        if (outAlreadySatisfied) *outAlreadySatisfied = YES;
        return YES;
    }
    if (!rdna4_event_is_shared(ev) || !rdna4_shared_event_timeline_enabled()) {
        return NO;
    }
    if (rdna4_event_failed(ev, target)) {
        return NO;
    }
    uint64_t cpuVal = [(id<MTLSharedEvent>)ev signaledValue];
    if (cpuVal >= target) {
        RDNA4EventTimelineBox *box = rdna4_event_get_box(ev);
        if (box && box->_handle != 0u && RDNA4R.timelineSync.capable) {
            (void)gm_timeline_signal(&RDNA4R.timelineSync, box->_handle, cpuVal, NULL);
        }
        if (outAlreadySatisfied) *outAlreadySatisfied = YES;
        return YES;
    }
    RDNA4EventTimelineBox *box = rdna4_event_get_box(ev);
    if (!box || box->_vkSem == VK_NULL_HANDLE) {
        return NO;
    }
    if (atomic_load_explicit(&box->_lastObservedVal, memory_order_acquire) >= target ||
        rdna4_event_query_timeline_value(ev) >= target) {
        if (outAlreadySatisfied) *outAlreadySatisfied = YES;
        return YES;
    }
    if (atomic_load_explicit(&box->_submittedGpuSig, memory_order_acquire) >= target) {
        if (cpuVal > 0ull && box->_handle != 0u && RDNA4R.timelineSync.capable) {
            (void)gm_timeline_signal(&RDNA4R.timelineSync, box->_handle, cpuVal, NULL);
        }
        if (outSem) *outSem = box->_vkSem;
        return YES;
    }

    /* A producer in this process already committed a signal >= target and is dispatching
     * its vkQueueSubmit; wait briefly (~us, capped at 5ms) for submit publication. */
    if (atomic_load_explicit(&box->_committedGpuSig, memory_order_acquire) >= target &&
        atomic_load_explicit(&box->_pendingCommits, memory_order_acquire) > 0u) {
        uint64_t waitCapNs = UINT64_C(5000000);
        if (timeoutNs > 0ull && timeoutNs < waitCapNs) waitCapNs = timeoutNs;
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        uint64_t totalNs = (uint64_t)deadline.tv_nsec + (waitCapNs % UINT64_C(1000000000));
        deadline.tv_sec += (time_t)(waitCapNs / UINT64_C(1000000000) + totalNs / UINT64_C(1000000000));
        deadline.tv_nsec = (long)(totalNs % UINT64_C(1000000000));

        pthread_mutex_lock(&rdna4_event_state_mu);
        while (atomic_load_explicit(&box->_submittedGpuSig, memory_order_acquire) < target &&
               atomic_load_explicit(&box->_cpuSigVal, memory_order_acquire) < target &&
               atomic_load_explicit(&box->_committedGpuSig, memory_order_acquire) >= target &&
               atomic_load_explicit(&box->_pendingCommits, memory_order_acquire) > 0u) {
            NSNumber *failed = rdna4_event_failures ? [rdna4_event_failures objectForKey:ev] : nil;
            if ((failed && [failed unsignedLongLongValue] >= target) ||
                gm_vk_is_quarantined(&RDNA4R.coreDev)) {
                break;
            }
            if (pthread_cond_timedwait(&rdna4_event_state_cond, &rdna4_event_state_mu, &deadline) == ETIMEDOUT) {
                break;
            }
        }
        pthread_mutex_unlock(&rdna4_event_state_mu);

        cpuVal = [(id<MTLSharedEvent>)ev signaledValue];
        if (cpuVal >= target) {
            if (box->_handle != 0u && RDNA4R.timelineSync.capable) {
                (void)gm_timeline_signal(&RDNA4R.timelineSync, box->_handle, cpuVal, NULL);
            }
            if (outAlreadySatisfied) *outAlreadySatisfied = YES;
            return YES;
        }
        if (atomic_load_explicit(&box->_lastObservedVal, memory_order_acquire) >= target ||
            rdna4_event_query_timeline_value(ev) >= target) {
            if (outAlreadySatisfied) *outAlreadySatisfied = YES;
            return YES;
        }
        if (atomic_load_explicit(&box->_submittedGpuSig, memory_order_acquire) >= target) {
            if (cpuVal > 0ull && box->_handle != 0u && RDNA4R.timelineSync.capable) {
                (void)gm_timeline_signal(&RDNA4R.timelineSync, box->_handle, cpuVal, NULL);
            }
            if (outSem) *outSem = box->_vkSem;
            return YES;
        }
    }
    return NO;
}

/* Validates that a GPU timeline signal for ev at val is strictly fresh and
 * monotonic against observed CPU, kernel-timeline, and submitted GPU values.
 * Prevents -EINVAL (-22) CS rejections when a shared event has already advanced
 * and prevents out-of-order RELEASE_MEM64 from regressing a timeline WB slot. */
GARNET_INTERNAL BOOL rdna4_event_prepare_gpu_signal(id ev,
                                                    uint64_t val,
                                                    VkSemaphore *outSem) {
    if (outSem) *outSem = VK_NULL_HANDLE;
    if (!ev || val == 0ull) return NO;
    if (rdna4_event_failed(ev, val)) return NO;
    VkSemaphore sem = rdna4_event_vk_timeline(ev);
    if (sem == VK_NULL_HANDLE) return NO;
    if (rdna4_event_is_shared(ev)) {
        RDNA4EventTimelineBox *box = rdna4_event_get_box(ev);
        const uint64_t cpuVal = [(id<MTLSharedEvent>)ev signaledValue];
        const uint64_t tlVal = rdna4_event_query_timeline_value(ev);
        const uint64_t subVal = box
            ? atomic_load_explicit(&box->_submittedGpuSig, memory_order_acquire)
            : 0ull;
        const uint64_t boxCpu = box
            ? atomic_load_explicit(&box->_cpuSigVal, memory_order_acquire)
            : 0ull;
        const uint64_t maxCpu = (cpuVal > boxCpu) ? cpuVal : boxCpu;
        if (!gm_timeline_signal_is_fresh(val, maxCpu, tlVal, subVal)) {
            return NO;
        }
    } else {
        const uint64_t plainVal = rdna4_event_value(ev);
        const uint64_t tlVal = rdna4_event_query_timeline_value(ev);
        if (!gm_timeline_signal_is_fresh(val, plainVal, tlVal, 0ull)) {
            return NO;
        }
    }
    if (outSem) *outSem = sem;
    return YES;
}

GARNET_INTERNAL int rdna4_event_wait_plain(id ev, uint64_t target, uint64_t timeoutNs) {
    if (!ev) return 1;
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    uint64_t addNs = timeoutNs ? timeoutNs : UINT64_C(5000000000);
    uint64_t totalNs = (uint64_t)deadline.tv_nsec + (addNs % UINT64_C(1000000000));
    deadline.tv_sec += (time_t)(addNs / UINT64_C(1000000000) + totalNs / UINT64_C(1000000000));
    deadline.tv_nsec = (long)(totalNs % UINT64_C(1000000000));

    pthread_mutex_lock(&rdna4_event_state_mu);
    for (;;) {
        NSNumber *cur = [rdna4_plain_event_map() objectForKey:ev];
        if (cur && [cur unsignedLongLongValue] >= target) {
            pthread_mutex_unlock(&rdna4_event_state_mu);
            return 1;
        }
        NSNumber *failed = rdna4_event_failures ? [rdna4_event_failures objectForKey:ev] : nil;
        if ((failed && [failed unsignedLongLongValue] >= target) ||
            gm_vk_is_quarantined(&RDNA4R.coreDev)) {
            pthread_mutex_unlock(&rdna4_event_state_mu);
            return -1;
        }
        int rc = pthread_cond_timedwait(&rdna4_event_state_cond, &rdna4_event_state_mu, &deadline);
        if (rc == ETIMEDOUT) {
            cur = [rdna4_plain_event_map() objectForKey:ev];
            int ok = (cur && [cur unsignedLongLongValue] >= target) ? 1 : 0;
            pthread_mutex_unlock(&rdna4_event_state_mu);
            return ok;
        }
    }
}

GARNET_INTERNAL gm_timeline_wait_rc_t rdna4_event_await_timeline(id ev, uint64_t target, uint64_t timeoutNs) {
    if (!rdna4_event_is_shared(ev)) return GM_TL_WAIT_FALLBACK;
    if ([(id<MTLSharedEvent>)ev signaledValue] >= target) return GM_TL_WAIT_SATISFIED;
    if (rdna4_event_failed(ev, target)) return GM_TL_WAIT_POISONED;
    if (rdna4_event_query_timeline_value(ev) >= target) return GM_TL_WAIT_SATISFIED;
    if (!RDNA4R.timelineSync.capable) return GM_TL_WAIT_FALLBACK;

    uint32_t h = rdna4_event_ensure_timeline_handle(ev);
    RDNA4EventTimelineBox *box = rdna4_event_get_box(ev);
    if (h == 0u || !box) return GM_TL_WAIT_FALLBACK;

    /* Forward direct CPU-side MTLSharedEvent.signaledValue updates into the kernel timeline
     * so IRQ async waiters wake immediately without polling. Capture box strongly so handle
     * lifetime stays pinned until the listener callback runs. */
    static dispatch_queue_t g_evBridgeQ = nil;
    static MTLSharedEventListener *g_evBridgeListener = nil;
    static dispatch_once_t evOnce;
    dispatch_once(&evOnce, ^{
        g_evBridgeQ = dispatch_queue_create("org.garnet.metal.event-bridge", DISPATCH_QUEUE_CONCURRENT);
        g_evBridgeListener = [[MTLSharedEventListener alloc] initWithDispatchQueue:g_evBridgeQ];
    });
    if (g_evBridgeListener) {
        [(id<MTLSharedEvent>)ev notifyListener:g_evBridgeListener atValue:target
                                         block:^(id<MTLSharedEvent> e, uint64_t v) {
            (void)e;
            if (box->_handle != 0u) {
                (void)gm_timeline_signal(&RDNA4R.timelineSync, box->_handle, v >= target ? v : target, NULL);
            }
            rdna4_schedule_kick();
        }];
    }

    if ([(id<MTLSharedEvent>)ev signaledValue] >= target) {
        (void)gm_timeline_signal(&RDNA4R.timelineSync, h, target, NULL);
        return GM_TL_WAIT_SATISFIED;
    }
    if (rdna4_event_failed(ev, target)) return GM_TL_WAIT_POISONED;

    if (RDNA4R.timelineSync.async_capable) {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        rdna4_tl_async_waiter_t *w = sem ? (rdna4_tl_async_waiter_t *)calloc(1u, sizeof(*w)) : NULL;
        if (w) {
            w->sem_ref = (void *)CFBridgingRetain(sem);
            atomic_init(&w->result_kr, 0);
            atomic_init(&w->refs, 2u); /* 1 for caller, 1 for Mach wake callback */
            gm_timeline_wait_rc_t arm = gm_timeline_wait_async(&RDNA4R.timelineSync, h, target,
                                                               rdna4_tl_async_wake_cb, w);
            if (arm == GM_TL_WAIT_SATISFIED) {
                rdna4_tl_async_waiter_release(w); /* callback will not fire */
                rdna4_tl_async_waiter_release(w);
                return GM_TL_WAIT_SATISFIED;
            }
            if (arm == GM_TL_WAIT_ARMED) {
                dispatch_time_t dt = (timeoutNs == UINT64_MAX)
                                         ? DISPATCH_TIME_FOREVER
                                         : dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeoutNs);
                long timedOut = dispatch_semaphore_wait(sem, dt);
                int kr = atomic_load_explicit(&w->result_kr, memory_order_acquire);
                rdna4_tl_async_waiter_release(w);
                if (timedOut == 0) {
                    return ((uint32_t)kr == 0xe00002ebu) ? GM_TL_WAIT_POISONED : GM_TL_WAIT_SATISFIED;
                }
                if (rdna4_event_failed(ev, target)) return GM_TL_WAIT_POISONED;
                return (rdna4_event_value(ev) >= target)
                           ? GM_TL_WAIT_SATISFIED
                           : GM_TL_WAIT_TIMEOUT;
            }
            rdna4_tl_async_waiter_release(w); /* callback was not armed */
            rdna4_tl_async_waiter_release(w);
            if (arm == GM_TL_WAIT_POISONED) return GM_TL_WAIT_POISONED;
        }
    }

    return gm_timeline_wait_sync(&RDNA4R.timelineSync, h, target, timeoutNs, NULL);
}

GARNET_INTERNAL BOOL rdna4_event_failed(id ev, uint64_t val) {
    if (!ev) return NO;
    pthread_mutex_lock(&rdna4_event_state_mu);
    NSNumber *failed = rdna4_event_failures ? [rdna4_event_failures objectForKey:ev] : nil;
    BOOL mapFailed = (failed && [failed unsignedLongLongValue] >= val);
    pthread_mutex_unlock(&rdna4_event_state_mu);
    if (mapFailed) return YES;
    if ([ev respondsToSelector:@selector(rdna4Failed)]) {
        return ((BOOL (*)(id, SEL))objc_msgSend)(ev, @selector(rdna4Failed));
    }
    return NO;
}

GARNET_INTERNAL void rdna4_event_fail_signals(NSArray *unsignaled) {
    if (!unsignaled.count) return;
    NSError *err = rdna4_err(70, @"event signal producer failed");
    pthread_mutex_lock(&rdna4_event_state_mu);
    NSMapTable *failures = rdna4_event_failure_map();
    for (id item in unsignaled) {
        id ev = nil;
        uint64_t val = UINT64_MAX;
        if ([item isKindOfClass:[NSArray class]] && [(NSArray *)item count] >= 2) {
            ev = ((NSArray *)item)[0];
            val = [((NSArray *)item)[1] unsignedLongLongValue];
        } else if ([item isKindOfClass:[NSDictionary class]]) {
            ev = item[@"event"];
            if (item[@"value"]) val = [item[@"value"] unsignedLongLongValue];
        } else {
            ev = item;
        }
        if (!ev) continue;
        NSNumber *old = [failures objectForKey:ev];
        if (!old || [old unsignedLongLongValue] < val) {
            [failures setObject:@(val) forKey:ev];
        }
    }
    pthread_cond_broadcast(&rdna4_event_state_cond);
    pthread_mutex_unlock(&rdna4_event_state_mu);

    for (id item in unsignaled) {
        id ev = [item isKindOfClass:[NSDictionary class]] ? item[@"event"] :
                ([item isKindOfClass:[NSArray class]] && [(NSArray *)item count] > 0) ? ((NSArray *)item)[0] : item;
        if (ev && [ev respondsToSelector:@selector(rdna4FailWithError:)]) {
            ((void (*)(id, SEL, id))objc_msgSend)(ev, @selector(rdna4FailWithError:), err);
        }
    }
}

@implementation RDNA4CommandSegment
- (instancetype)init {
    self = [super init];
    if (!self) return nil;
    waits = [NSMutableArray array];
    signals = [NSMutableArray array];
    fenceUpdates = [NSMutableArray array];
    fenceWaits = [NSMutableArray array];
    return self;
}
@end

@implementation RDNA4TimelineWaitEntry
@end

@implementation RDNA4CommandQueue

+ (void)load {
    const char *n[] = { "MTLCommandQueue", "MTLCommandQueueSPI" };
    rdna4_add_protocols(self, n, 2u, "RDNA4CommandQueue");
}

- (instancetype)initWithDevice:(id)dev {
    return [self initWithDevice:dev descriptor:nil error:NULL];
}

- (instancetype)initWithDevice:(id)dev descriptor:(id)desc error:(NSError **)err {
    Class qdCls = NSClassFromString(@"MTLCommandQueueDescriptor");
    id qd = desc ? [desc copy] : (qdCls ? [qdCls new] : nil);
    if (qd) {
        if ([[qd valueForKey:@"maxCommandBufferCount"] unsignedIntegerValue] == 0u) {
            [qd setValue:@64 forKey:@"maxCommandBufferCount"];
        }
        if (!desc && [qd respondsToSelector:NSSelectorFromString(@"setCommitSynchronously:")] &&
            access("/private/tmp/garnet-async-commit", F_OK) != 0) {
            [qd setValue:@YES forKey:@"commitSynchronously"];
        }
        self = [super initWithDevice:dev descriptor:qd];
    } else {
        self = [super initWithDevice:dev];
    }
    if (!self) {
        if (err) *err = rdna4_err(50, @"_MTLCommandQueue designated init returned nil");
        return nil;
    }
    _dev = dev;
    _gpuPriority = 2u; /* MTLGPUPriorityNormal */
    _bgPriority = 4u;  /* MTLGPUPriorityLow */
    _residencySets = [NSMutableArray array];
    _tlWaiters = [NSMutableArray array];
    _heldCBs = [NSMutableArray array];
    garnet_vkpool_init(&_cmdPool, GARNET_VKPOOL_CMD_CAP);
    garnet_vkpool_init(&_computeCmdPool, GARNET_VKPOOL_CMD_CAP);
    atomic_init(&_orderLastWasCompute, 0);
    atomic_init(&_gfxSticky, 0);
    pthread_mutex_init(&_resMu, NULL);
    pthread_mutex_init(&_poolMu, NULL);
    pthread_mutex_init(&_commitMu, NULL);
    pthread_mutex_init(&_tlWaitMu, NULL);
    pthread_mutex_init(&_heldMu, NULL);
    pthread_mutex_init(&_heldFlushMu, NULL);
    if (![self rdna4EnsureQueueReady]) {
        if (err) *err = rdna4_err(50, @"RADV Vulkan backend unavailable for command queue");
        return nil;
    }
    if (desc && [desc respondsToSelector:@selector(label)]) {
        id lbl = ((id (*)(id, SEL))objc_msgSend)(desc, @selector(label));
        if ([lbl isKindOfClass:NSString.class]) _lbl = [(NSString *)lbl copy];
    }
    if (desc && [desc respondsToSelector:NSSelectorFromString(@"isOpenGLQueue")]) {
        _isOpenGLQueue = ((BOOL (*)(id, SEL))objc_msgSend)(desc, NSSelectorFromString(@"isOpenGLQueue"));
    }
    return self;
}

- (BOOL)isOpenGLQueue { return _isOpenGLQueue; }

- (BOOL)rdna4EnsureQueueReady {
    if (!RDNA4R.ok) (void)rdna4_radv_open(NULL);
    if (!RDNA4R.ok) return NO;
    rdna4_recover_if_quarantined();
    BOOL doPrewarm = NO;
    pthread_mutex_lock(&_poolMu);
    if (!_schedReady) {
        bool forceSerial = (access(GM_SERIAL_QUEUE_KILL, F_OK) == 0);
        gm_cmd_sched_init(&_sched, &RDNA4R.coreDev, &RDNA4R.managedMgr, &RDNA4P.core, forceSerial);
        if (_sched.gfx_tl_khandle != 0u && _sched.gfx_timeline != VK_NULL_HANDLE) {
            rdna4_pm4_register_timeline_sem(_sched.gfx_tl_khandle, _sched.gfx_timeline);
        }
        if (_sched.compute_tl_khandle != 0u && _sched.compute_timeline != VK_NULL_HANDLE) {
            rdna4_pm4_register_timeline_sem(_sched.compute_tl_khandle, _sched.compute_timeline);
        }
        if (RDNA4R.coreDev.vk.create_command_pool) {
            VkCommandPoolCreateInfo gci = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT |
                         VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                .queueFamilyIndex = RDNA4R.qfi,
            };
            (void)RDNA4R.coreDev.vk.create_command_pool(RDNA4R.dev, &gci, NULL, &_gfxPool);
            if (RDNA4R.asyncComputeOn && RDNA4R.computeQfi != RDNA4R.qfi) {
                VkCommandPoolCreateInfo cci = {
                    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT |
                             VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                    .queueFamilyIndex = RDNA4R.computeQfi,
                };
                (void)RDNA4R.coreDev.vk.create_command_pool(RDNA4R.dev, &cci, NULL, &_compPool);
            }
        }
        _schedReady = YES;
        doPrewarm = rdna4_is_ws();
    }
    pthread_mutex_unlock(&_poolMu);
    if (doPrewarm) rdna4_dp_prewarm(2u);
    return YES;
}

- (instancetype)initWithDevice:(id)dev descriptor:(id)desc {
    return [self initWithDevice:dev descriptor:desc error:NULL];
}

- (void)dealloc {
    [self rdna4FlushHeldCommandBuffers];
    BOOL destroySched = NO;
    pthread_mutex_lock(&_poolMu);
    garnet_vkpool_drain(&_cmdPool, NULL, GARNET_VKPOOL_CMD_CAP);
    garnet_vkpool_drain(&_computeCmdPool, NULL, GARNET_VKPOOL_CMD_CAP);
    if (RDNA4R.ok && RDNA4R.coreDev.vk.destroy_command_pool) {
        if (_compPool != VK_NULL_HANDLE) {
            RDNA4R.coreDev.vk.destroy_command_pool(RDNA4R.dev, _compPool, NULL);
            _compPool = VK_NULL_HANDLE;
        }
        if (_gfxPool != VK_NULL_HANDLE) {
            RDNA4R.coreDev.vk.destroy_command_pool(RDNA4R.dev, _gfxPool, NULL);
            _gfxPool = VK_NULL_HANDLE;
        }
    }
    destroySched = _schedReady;
    _schedReady = NO;
    pthread_mutex_unlock(&_poolMu);
    if (destroySched) {
        (void)rdna4_pm4_reclaim_ib_ring_timelines();
        if (_sched.gfx_tl_khandle != 0u) rdna4_pm4_unregister_timeline_sem(_sched.gfx_tl_khandle);
        if (_sched.compute_tl_khandle != 0u) rdna4_pm4_unregister_timeline_sem(_sched.compute_tl_khandle);
        gm_cmd_sched_destroy(&_sched);
    }
    pthread_mutex_destroy(&_heldFlushMu);
    pthread_mutex_destroy(&_heldMu);
    pthread_mutex_destroy(&_tlWaitMu);
    pthread_mutex_destroy(&_commitMu);
    pthread_mutex_destroy(&_poolMu);
    pthread_mutex_destroy(&_resMu);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (void)insertDebugCaptureBoundary {}

/* ---- MTLCommandQueueSPI priority, queue, and lifecycle selectors ---- */
- (BOOL)setGPUPriority:(NSUInteger)priority {
    return [self setGPUPriority:priority offset:0];
}

- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset {
    _gpuPriority = priority;
    _gpuPriorityOffset = offset;
    return YES;
}

- (NSUInteger)getGPUPriority { return _gpuPriority; }

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority {
    return [self setBackgroundGPUPriority:priority offset:0];
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset {
    _bgPriority = priority;
    _bgPriorityOffset = offset;
    return YES;
}

- (NSUInteger)getBackgroundGPUPriority { return _bgPriority; }

- (BOOL)_setGPUPriority:(NSUInteger)priority backgroundPriority:(NSUInteger)bgPriority {
    _gpuPriority = priority;
    _bgPriority = bgPriority;
    return YES;
}

- (void)setCompletionQueue:(dispatch_queue_t)queue { _completionQueue = queue; }
- (void)setSubmissionQueue:(dispatch_queue_t)queue { _submissionQueue = queue; }
- (BOOL)skipRender { return _skipRender; }
- (void)setSkipRender:(BOOL)skip { _skipRender = skip; }
- (BOOL)isProfilingEnabled { return _profilingEnabled; }
- (void)setProfilingEnabled:(BOOL)e { _profilingEnabled = e; }

#define GM_HELD_CB_BATCH_CAP 8u

- (void)rdna4HoldCommandBuffer:(RDNA4CommandBuffer *)cb {
    if (!cb) return;
    BOOL needFlush = NO;
    BOOL scheduleTimer = NO;
    pthread_mutex_lock(&_heldMu);
    if (![_heldCBs containsObject:cb]) {
        [_heldCBs addObject:cb];
    }
    if (_heldCBs.count >= GM_HELD_CB_BATCH_CAP) {
        needFlush = YES;
    } else if (!_heldFlushTimerPending) {
        _heldFlushTimerPending = YES;
        scheduleTimer = YES;
    }
    pthread_mutex_unlock(&_heldMu);
    if (needFlush) {
        [self rdna4FlushHeldCommandBuffers];
        return;
    }
    if (scheduleTimer) {
        __weak RDNA4CommandQueue *weakSelf = self;
        const qos_class_t flushQos = rdna4_is_ws() ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_USER_INITIATED;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)GM_HELD_CB_FLUSH_NS),
                       dispatch_get_global_queue(flushQos, 0), ^{
            RDNA4CommandQueue *strongSelf = weakSelf;
            if (!strongSelf) return;
            pthread_mutex_lock(&strongSelf->_heldMu);
            strongSelf->_heldFlushTimerPending = NO;
            const BOOL hasHeld = (strongSelf->_heldCBs.count > 0u);
            pthread_mutex_unlock(&strongSelf->_heldMu);
            if (hasHeld) {
                [strongSelf rdna4FlushHeldCommandBuffers];
            }
        });
    }
}

- (void)rdna4FlushHeldCommandBuffers {
    pthread_mutex_lock(&_heldFlushMu);
    NSArray<RDNA4CommandBuffer *> *toFlush = nil;
    pthread_mutex_lock(&_heldMu);
    if (_heldCBs.count > 0u) {
        toFlush = [_heldCBs copy];
        [_heldCBs removeAllObjects];
    }
    pthread_mutex_unlock(&_heldMu);
    for (RDNA4CommandBuffer *h in toFlush) {
        [h rdna4FlushFromHold];
    }
    pthread_mutex_unlock(&_heldFlushMu);
}

- (void)rdna4FlushHeldAndCommit:(RDNA4CommandBuffer *)cb {
    pthread_mutex_lock(&_heldFlushMu);
    NSArray<RDNA4CommandBuffer *> *toFlush = nil;
    pthread_mutex_lock(&_heldMu);
    if (_heldCBs.count > 0u) {
        toFlush = [_heldCBs copy];
        [_heldCBs removeAllObjects];
    }
    pthread_mutex_unlock(&_heldMu);
    for (RDNA4CommandBuffer *h in toFlush) {
        [h rdna4FlushFromHold];
    }
    if (cb && !atomic_load_explicit(&cb->_committed, memory_order_acquire)) {
        if (![cb rdna4Finish:NULL]) rdna4_ios_end_pending_publish(cb->_core.cb_id);
    }
    pthread_mutex_unlock(&_heldFlushMu);
}

- (void)submitCommandBuffers:(const id<MTLCommandBuffer> *)cbs count:(NSUInteger)count {
    [self rdna4FlushHeldCommandBuffers];
    if (!cbs) return;
    for (NSUInteger i = 0; i < count; ++i) {
        if ([cbs[i] isKindOfClass:RDNA4CommandBuffer.class]) {
            [(RDNA4CommandBuffer *)cbs[i] commit];
        }
    }
}

- (void)completeCommandBuffers:(const id<MTLCommandBuffer> *)cbs count:(NSUInteger)count {
    [self rdna4FlushHeldCommandBuffers];
    if (!cbs) return;
    for (NSUInteger i = 0; i < count; ++i) {
        if ([cbs[i] isKindOfClass:RDNA4CommandBuffer.class]) {
            [(RDNA4CommandBuffer *)cbs[i] waitUntilCompleted];
        }
    }
}

- (void)finish {
    [self rdna4FlushHeldCommandBuffers];
    if (!RDNA4R.ok) return;
    const uint64_t dl = rdna4_now() + gm_azero_drain_budget_ns(rdna4_is_ws() ? true : false);
    if (RDNA4R.q != VK_NULL_HANDLE) {
        (void)rdna4_drain_queue_bounded(RDNA4R.q, 0, gm_deadline_remaining_ns(rdna4_now(), dl));
    }
    if (RDNA4R.asyncComputeOn && RDNA4R.coreDev.compute_q != VK_NULL_HANDLE) {
        (void)rdna4_drain_queue_bounded(RDNA4R.coreDev.compute_q, 1, gm_deadline_remaining_ns(rdna4_now(), dl));
    }
}

- (BOOL)rdna4QueuePrefersGfx {
    return atomic_load_explicit(&_gfxSticky, memory_order_acquire) != 0;
}

- (void)rdna4MarkQueueUsedGfx {
    atomic_store_explicit(&_gfxSticky, 1, memory_order_release);
}

- (BOOL)rdna4OrderLastWasCompute {
    return atomic_load_explicit(&_orderLastWasCompute, memory_order_acquire) != 0;
}

- (void)rdna4NoteQueueSubmittedCompute:(BOOL)isCompute {
    atomic_store_explicit(&_orderLastWasCompute, isCompute ? 1 : 0, memory_order_release);
}

- (VkCommandBuffer)rdna4AllocCmdFromPool:(VkCommandPool *)outPool compute:(BOOL)isCompute {
    if (outPool) *outPool = VK_NULL_HANDLE;
    if (![self rdna4EnsureQueueReady] || !RDNA4R.coreDev.vk.allocate_command_buffers)
        return VK_NULL_HANDLE;
    pthread_mutex_lock(&_poolMu);
    VkCommandPool pool = VK_NULL_HANDLE;
    garnet_vkpool_t *cache = NULL;
    if (isCompute && _compPool != VK_NULL_HANDLE) {
        pool = _compPool;
        cache = &_computeCmdPool;
    } else {
        pool = (_gfxPool != VK_NULL_HANDLE) ? _gfxPool : RDNA4R.opool;
        cache = (_gfxPool != VK_NULL_HANDLE) ? &_cmdPool : NULL;
    }
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (cache) {
        cmd = (VkCommandBuffer)(uintptr_t)garnet_vkpool_pop(cache);
    }
    if (cmd == VK_NULL_HANDLE && pool != VK_NULL_HANDLE) {
        VkCommandBufferAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1u,
        };
        if (RDNA4R.coreDev.vk.allocate_command_buffers(RDNA4R.dev, &ai, &cmd) != VK_SUCCESS) {
            cmd = VK_NULL_HANDLE;
        }
    }
    pthread_mutex_unlock(&_poolMu);
    if (cmd != VK_NULL_HANDLE && outPool) *outPool = pool;
    return cmd;
}

- (VkCommandBuffer)rdna4AllocCmdFromPool:(VkCommandPool *)outPool {
    return [self rdna4AllocCmdFromPool:outPool compute:NO];
}

- (void)rdna4FreeCmd:(VkCommandBuffer)cmd pool:(VkCommandPool)pool {
    if (cmd == VK_NULL_HANDLE || pool == VK_NULL_HANDLE || !RDNA4R.ok) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    pthread_mutex_lock(&_poolMu);
    garnet_vkpool_t *cache = (pool == _compPool && _compPool != VK_NULL_HANDLE)
        ? &_computeCmdPool
        : ((pool == _gfxPool && _gfxPool != VK_NULL_HANDLE) ? &_cmdPool : NULL);
    if (cache && !gm_vk_is_quarantined(&RDNA4R.coreDev) && vk->reset_command_buffer &&
        vk->reset_command_buffer(cmd, 0u) == VK_SUCCESS) {
        if (garnet_vkpool_push(cache, (uint64_t)(uintptr_t)cmd)) {
            pthread_mutex_unlock(&_poolMu);
            return;
        }
    }
    if (vk->free_command_buffers) {
        vk->free_command_buffers(RDNA4R.dev, pool, 1u, &cmd);
    }
    pthread_mutex_unlock(&_poolMu);
}

static dispatch_queue_t gm_tl_waiter_dispatch_queue(void) {
    static dispatch_queue_t g_tlWaitQ = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = rdna4_is_ws()
            ? dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INTERACTIVE, 0)
            : DISPATCH_QUEUE_CONCURRENT;
        g_tlWaitQ = dispatch_queue_create("org.garnet.metal.tl-waiter", attr);
    });
    return g_tlWaitQ;
}

GARNET_INTERNAL dispatch_queue_t gm_cb_retire_dispatch_queue(void) {
    static dispatch_queue_t g_tlRetireQ = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = rdna4_is_ws()
            ? dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0)
            : DISPATCH_QUEUE_SERIAL;
        g_tlRetireQ = dispatch_queue_create("org.garnet.metal.cb-retire", attr);
    });
    return g_tlRetireQ;
}

static pthread_once_t g_noTlBatchOnce = PTHREAD_ONCE_INIT;
static BOOL           g_noTlBatchCached = NO;
static void gm_init_no_tl_batch(void) {
    const char *noBatch = getenv("GARNET_NO_TIMELINE_BATCH");
    g_noTlBatchCached = (noBatch && noBatch[0] == '1' && noBatch[1] == '\0') ? YES : NO;
}

- (void)rdna4EnqueueTimelineRetire:(RDNA4CommandBuffer *)cb signalVal:(uint64_t)sigVal isCompute:(BOOL)isCompute {
    if (!cb) return;
    pthread_once(&g_noTlBatchOnce, gm_init_no_tl_batch);
    const BOOL batchDisabled = g_noTlBatchCached;
    VkSemaphore sem = isCompute ? _sched.compute_timeline : _sched.gfx_timeline;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    const int canUseWaiter = RDNA4R.ok && garnet_qp_can_use_timeline_waiter(
        sem != VK_NULL_HANDLE,
        vk->wait_semaphores != NULL,
        vk->get_semaphore_counter_value != NULL,
        rdna4_is_ws() ? 1 : 0,
        0,
        sigVal,
        batchDisabled ? 1 : 0);
    if (!canUseWaiter) {
        dispatch_queue_t retireQ = gm_cb_retire_dispatch_queue();
        if (sigVal != 0ull) {
            /* Keep blocking timeline waits off the process-wide serial retireQ so multiple
             * WindowServer / direct-wait queues never head-of-line block or deadlock each
             * other's completion handlers while still preserving per-queue FIFO order. */
            dispatch_queue_t waitQ = nil;
            pthread_mutex_lock(&_tlWaitMu);
            if (!_directWaitQueue) {
                dispatch_queue_attr_t attr = rdna4_is_ws()
                    ? dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                              QOS_CLASS_USER_INTERACTIVE, 0)
                    : DISPATCH_QUEUE_SERIAL;
                _directWaitQueue = dispatch_queue_create("org.garnet.metal.direct-wait", attr);
            }
            waitQ = _directWaitQueue;
            pthread_mutex_unlock(&_tlWaitMu);
            if (waitQ) {
                dispatch_async(waitQ, ^{
                    @autoreleasepool {
                        BOOL ok = [cb rdna4WaitTimelineVal:sigVal onComputeQueue:isCompute];
                        [cb rdna4SetTimelineRetireResult:ok ? 1 : -1];
                        dispatch_async(retireQ, ^{
                            [cb rdna4RetireCompletedOnQueue:retireQ];
                        });
                    }
                });
                return;
            }
        }
        dispatch_async(retireQ, ^{
            [cb rdna4RetireCompletedOnQueue:retireQ];
        });
        return;
    }

    RDNA4TimelineWaitEntry *entry = [RDNA4TimelineWaitEntry new];
    entry->_sem = sem;
    entry->_val = sigVal;
    entry->_cb = cb;
    entry->_isCompute = isCompute;

    BOOL startWaiter = NO;
    dispatch_queue_t compQ = gm_cb_retire_dispatch_queue();
    pthread_mutex_lock(&_tlWaitMu);
    /* Append in strict Metal commit order across GFX + async compute so completion
     * handlers and FIFO retirement never overtake an earlier CB on the other queue. */
    [_tlWaiters addObject:entry];
    if (!_tlWaiterActive) {
        _tlWaiterActive = YES;
        startWaiter = YES;
    }
    pthread_mutex_unlock(&_tlWaitMu);
    if (!startWaiter) return;

    dispatch_async(gm_tl_waiter_dispatch_queue(), ^{
        VkSemaphore stallSem = VK_NULL_HANDLE;
        gm_tl_stall_t stall = {0};
        for (;;) {
            @autoreleasepool {
                VkSemaphore headSem = VK_NULL_HANDLE;
                uint64_t headVal = 0ull;
                pthread_mutex_lock(&self->_tlWaitMu);
                if (self->_tlWaiters.count == 0u) {
                    self->_tlWaiterActive = NO;
                    pthread_mutex_unlock(&self->_tlWaitMu);
                    break;
                }
                RDNA4TimelineWaitEntry *head = self->_tlWaiters[0];
                headSem = head->_sem;
                headVal = head->_val;
                pthread_mutex_unlock(&self->_tlWaitMu);

                VkResult r = VK_SUCCESS;
                uint64_t curVal = 0ull;
                if (gm_vk_is_quarantined(&RDNA4R.coreDev)) {
                    r = VK_ERROR_DEVICE_LOST;
                } else {
                    VkResult cr = vk->get_semaphore_counter_value(RDNA4R.dev, headSem, &curVal);
                    if (cr == VK_ERROR_DEVICE_LOST) {
                        rdna4_quarantine(self, cr);
                        r = cr;
                    } else if (cr != VK_SUCCESS || curVal < headVal) {
                        if (cr != VK_SUCCESS) curVal = 0ull;
                        VkSemaphoreWaitInfo wi = {
                            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                            .semaphoreCount = 1u,
                            .pSemaphores = &headSem,
                            .pValues = &headVal,
                        };
                        const uint64_t waitNs = gm_azero_drain_budget_ns(rdna4_is_ws() ? true : false);
                        r = vk->wait_semaphores(RDNA4R.dev, &wi, waitNs);
                        if (r == VK_ERROR_DEVICE_LOST) {
                            rdna4_quarantine(self, r);
                        } else if (r == VK_SUCCESS || r == VK_TIMEOUT) {
                            uint64_t afterVal = 0ull;
                            VkResult afterRes = vk->get_semaphore_counter_value(RDNA4R.dev, headSem, &afterVal);
                            if (afterRes == VK_ERROR_DEVICE_LOST) {
                                rdna4_quarantine(self, afterRes);
                                r = afterRes;
                            } else if (afterRes == VK_SUCCESS && afterVal > curVal) {
                                curVal = afterVal;
                            }
                        }
                    }
                }

                if (r == VK_SUCCESS && curVal < headVal) {
                    /* Treat SUCCESS without counter progress as timeout instead of faking completion. */
                    r = VK_TIMEOUT;
                }
                bool hung = false, poisoned = false;
                if (r == VK_TIMEOUT && RDNA4R.seqnoPage.attached &&
                    gm_seqno_page_is_faulted(&RDNA4R.seqnoPage, &hung, &poisoned) && hung) {
                    r = VK_ERROR_DEVICE_LOST;
                    rdna4_quarantine(self, r);
                }
                if (headSem != stallSem) {
                    stallSem = headSem;
                    stall = (gm_tl_stall_t){0};
                }
                if (r == VK_SUCCESS) {
                    stall = (gm_tl_stall_t){.progress = curVal};
                } else if (r == VK_TIMEOUT &&
                           gm_tl_keep_waiting(&stall, rdna4_is_ws(), curVal,
                                              gm_azero_drain_budget_ns(rdna4_is_ws() ? true : false))) {
                    /* Long work is not failed work. Complete what has finished and wait again. */
                    r = VK_SUCCESS;
                }

                NSMutableArray<RDNA4TimelineWaitEntry *> *ready = [NSMutableArray array];
                const int waitInt = (r == VK_SUCCESS) ? 0 : (int)r;
                const int isTimeout = (r == VK_TIMEOUT) ? 1 : 0;
                pthread_mutex_lock(&self->_tlWaitMu);
                while (self->_tlWaiters.count > 0u) {
                    RDNA4TimelineWaitEntry *e = self->_tlWaiters[0];
                    if (e->_sem != headSem) {
                        if (waitInt != 0 && !isTimeout) {
                            /* Hard error / device lost: drain queued waiters so callers never hang. */
                            [e->_cb rdna4SetTimelineRetireResult:-1];
                            [ready addObject:e];
                            [self->_tlWaiters removeObjectAtIndex:0u];
                            continue;
                        }
                        break;
                    }
                    int act = garnet_qp_tl_entry_action(waitInt, isTimeout, headVal, curVal, e->_val);
                    if (act == 1 || act == 2) {
                        [e->_cb rdna4SetTimelineRetireResult:(act == 1) ? 1 : -1];
                        [ready addObject:e];
                        [self->_tlWaiters removeObjectAtIndex:0u];
                    } else {
                        break;
                    }
                }
                pthread_mutex_unlock(&self->_tlWaitMu);

                if (ready.count > 0u) {
                    dispatch_async(compQ, ^{
                        for (RDNA4TimelineWaitEntry *e in ready) {
                            [e->_cb rdna4RetireCompletedOnQueue:compQ];
                        }
                    });
                }
            }
        }
    });
}

- (void)addResidencySet:(id<MTLResidencySet>)residencySet {
    if (![residencySet isKindOfClass:RDNA4ResidencySet.class]) return;
    pthread_mutex_lock(&_resMu);
    if (![_residencySets containsObject:(RDNA4ResidencySet *)residencySet])
        [_residencySets addObject:(RDNA4ResidencySet *)residencySet];
    pthread_mutex_unlock(&_resMu);
}

- (void)addResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self addResidencySet:residencySets[i]];
}

- (void)removeResidencySet:(id<MTLResidencySet>)residencySet {
    if (![residencySet isKindOfClass:RDNA4ResidencySet.class]) return;
    pthread_mutex_lock(&_resMu);
    [_residencySets removeObject:(RDNA4ResidencySet *)residencySet];
    pthread_mutex_unlock(&_resMu);
}

- (void)removeResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self removeResidencySet:residencySets[i]];
}

- (NSArray<RDNA4ResidencySnapshot *> *)rdna4ResidencySnapshots {
    pthread_mutex_lock(&_resMu);
    NSMutableArray<RDNA4ResidencySnapshot *> *out = [NSMutableArray arrayWithCapacity:_residencySets.count];
    for (RDNA4ResidencySet *rs in _residencySets) {
        RDNA4ResidencySnapshot *snap = [rs rdna4Snapshot];
        if (snap) [out addObject:snap];
    }
    pthread_mutex_unlock(&_resMu);
    return out;
}

- (id<MTLCommandBuffer>)commandBuffer {
    if (![self rdna4EnsureQueueReady]) return nil;
    return (id<MTLCommandBuffer>)[[RDNA4CommandBuffer alloc] initWithQueue:self retainedReferences:YES];
}

- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    if (![self rdna4EnsureQueueReady]) return nil;
    return (id<MTLCommandBuffer>)[[RDNA4CommandBuffer alloc] initWithQueue:self retainedReferences:NO];
}

- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)desc {
    if (![self rdna4EnsureQueueReady]) return nil;
    BOOL retained = (desc && [desc respondsToSelector:@selector(retainedReferences)]) ? desc.retainedReferences : YES;
    return (id<MTLCommandBuffer>)[[RDNA4CommandBuffer alloc] initWithQueue:self retainedReferences:retained];
}

@end
