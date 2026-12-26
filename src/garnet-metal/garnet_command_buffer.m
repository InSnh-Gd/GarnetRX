/*
 * garnet_command_buffer.m - Production RDNA4CommandBuffer ObjC ABI shell over
 * core/gm_command_sched: real VkCommandBuffer allocation/begin/end/submit/wait,
 * 4-deep bounded FIFO submission, CB-scoped Managed dirty upload filtering,
 * bounded shared-event waits, O(1) buffer-only residency checks, read-only NoCopy
 * writeback refusal, real IOSurface copy-back & publication, scheduled/completed
 * handlers, and deferred framebuffer/renderpass/query-pool/descriptor-pool reclamation.
 */
#include "garnet_metal_internal.h"
#include "garnet_resources_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_arguments_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_sparse_internal.h"
#include "garnet_buffer_ranges.h"
#include "garnet_fsr3_metal.h"
#include "core/gm_frame_pacing.h"
#include "pm4/gm_pm4_blit.h"
#include "../garnet-fx/garnet_fx_image_plan.h"

#ifndef GARNET_PM4_BLIT_CB_CAT_DECL
#define GARNET_PM4_BLIT_CB_CAT_DECL 1
@interface RDNA4CommandBuffer (GarnetPM4BlitCrossTU)
- (gm_pm4_status_t)rdna4NotePM4BlitEnter:(gm_pm4_blit_encoder_t *)enc;
- (void)rdna4NotePM4BlitWrite;
- (gm_pm4_status_t)rdna4LeavePM4Blit:(gm_pm4_blit_encoder_t *)enc;
- (void)rdna4FlushPM4BlitPostBarrierIfNeeded;
@end
#endif
#include <IOSurface/IOSurface.h>
#include <limits.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static gm_frame_pacing_state_t g_cbFramePacing;
static pthread_mutex_t g_cbFramePacingMu = PTHREAD_MUTEX_INITIALIZER;
static BOOL g_cbFramePacingEnabled = NO;
static BOOL g_cbGameModeEnabled = NO;

static inline void gm_cb_frame_pacing_ensure_init(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const bool isWs = rdna4_is_ws() ? true : false;
        const char *bid = nil;
        const char *prog = getprogname();
        const uint32_t euid = (uint32_t)geteuid();
        char profilePath[PATH_MAX];
        const char *pathPtr = NULL;
        if (!isWs && euid != 0u) {
            NSString *nsBid = [[NSBundle mainBundle] bundleIdentifier];
            if (nsBid) bid = [nsBid UTF8String];
            if (gm_frame_pacing_default_profile_path(getenv("HOME"), profilePath, sizeof(profilePath))) {
                pathPtr = profilePath;
            }
        }
        gm_frame_pacing_policy_t pol;
        gm_frame_pacing_resolve_policy(isWs, bid, prog, euid,
                                       getenv("GARNET_FPS_CAP"),
                                       getenv("GARNET_GAME_MODE"),
                                       pathPtr, &pol);
        gm_frame_pacing_init(&g_cbFramePacing, &pol);
        g_cbFramePacingEnabled = (!pol.exempt && pol.max_fps > 0u) ? YES : NO;
        g_cbGameModeEnabled = (!pol.exempt && pol.game_mode != 0u) ? YES : NO;
    });
}

static inline void gm_cb_apply_game_mode_if_active(void) {
    if (__builtin_expect(!g_cbGameModeEnabled, 1)) return;
    gm_frame_pacing_apply_thread_qos(&g_cbFramePacing.policy);
}

static inline void gm_cb_pace_present_if_active(void) {
    if (__builtin_expect(!g_cbFramePacingEnabled, 1)) return;
    pthread_mutex_lock(&g_cbFramePacingMu);
    (void)gm_frame_pacing_pace_now(&g_cbFramePacing);
    pthread_mutex_unlock(&g_cbFramePacingMu);
}

GARNET_INTERNAL_EXTERN VkResult rdna4_drain_queue_bounded(VkQueue q, int queueKind, uint64_t budgetNs);

@interface GarnetFXRetirement : NSObject {
@public
    id owner;
    garnet_fx_submission_t submission;
}
@end

@implementation GarnetFXRetirement
- (void)dealloc {
    if (submission.release) submission.release(submission.context);
}
@end

@implementation GarnetIOSWriteback
@end

static BOOL gm_cb_record_linear_init(VkCommandBuffer cmd,
                                     NSArray<RDNA4Texture *> *textures,
                                     BOOL isCompute,
                                     NSMutableArray<RDNA4Texture *> *transitionedOut) {
    if (cmd == VK_NULL_HANDLE || !textures.count || !RDNA4R.ok) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->cmd_pipeline_barrier) return NO;
    BOOL recorded = NO;
    NSMutableSet<RDNA4Texture *> *seenRoots = [NSMutableSet setWithCapacity:textures.count];
    for (RDNA4Texture *tex in textures) {
        if (!tex || ![tex rdna4LinearNeedsInit]) continue;
        RDNA4Texture *root = tex;
        while (root && root->_parentTex) root = root->_parentTex;
        if (!root || root->_img == VK_NULL_HANDLE) continue;
        if ([seenRoots containsObject:root]) continue;
        [seenRoots addObject:root];
        if (root->_iosLinear && root->_ios &&
            IOSurfaceGetSeed(root->_ios) != root->_iosLastSeed) {
            if (IOSurfaceLock(root->_ios, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
                IOSurfaceUnlock(root->_ios, kIOSurfaceLockReadOnly, NULL);
            }
        }
        const RDNA4Fmt *f = rdna4_fmt(root->_pf);
        const VkImageLayout oldLay = (root->_layout == VK_IMAGE_LAYOUT_PREINITIALIZED)
            ? VK_IMAGE_LAYOUT_PREINITIALIZED
            : VK_IMAGE_LAYOUT_GENERAL;
        VkImageMemoryBarrier b = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT,
            .dstAccessMask = isCompute
                ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                   VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT)
                : (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                   VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                   VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT),
            .oldLayout = oldLay,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = root->_img,
            .subresourceRange = {
                .aspectMask = f ? f->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0u,
                .levelCount = (uint32_t)(root->_mips ? root->_mips : 1u),
                .baseArrayLayer = 0u,
                .layerCount = (uint32_t)(root->_arr ? root->_arr : 1u),
            },
        };
        vk->cmd_pipeline_barrier(
            cmd,
            VK_PIPELINE_STAGE_HOST_BIT,
            isCompute ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
                      : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0u, 0u, NULL, 0u, NULL, 1u, &b);
        if (transitionedOut) [transitionedOut addObject:root];
        recorded = YES;
    }
    return recorded;
}

#ifdef GARNET_METAL_MODULAR_BUILD
GARNET_INTERNAL_EXTERN void rdna4_vram_pressure_tick(uint64_t completedSerial, uint64_t nowNs, BOOL emergencyOom);
GARNET_INTERNAL_EXTERN BOOL rdna4_shared_event_timeline_enabled(void);
GARNET_INTERNAL_EXTERN void rdna4_event_propagate_gpu_signal_async(id ev, uint64_t target);
GARNET_INTERNAL_EXTERN BOOL rdna4_event_note_gpu_commit(id ev, uint64_t val);
GARNET_INTERNAL_EXTERN void rdna4_event_note_gpu_submit(id ev, uint64_t val, BOOL decPending);
GARNET_INTERNAL_EXTERN void rdna4_event_cancel_gpu_commit(id ev);
GARNET_INTERNAL_EXTERN BOOL rdna4_event_prepare_gpu_wait(id ev, uint64_t target, uint64_t timeoutNs,
                                                         VkSemaphore *outSem, BOOL *outAlreadySatisfied);
GARNET_INTERNAL_EXTERN BOOL rdna4_event_prepare_gpu_signal(id ev, uint64_t val, VkSemaphore *outSem);
#endif

/* Release the _MTLCommandQueue semaphore permit acquired in -[_MTLCommandBuffer initWithQueue:...]
 * so workloads committing >64 command buffers before autorelease drain do not deadlock. */
static inline void gm_cb_signal_available(id cb) {
    static SEL s_sigSel = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        s_sigSel = NSSelectorFromString(@"signalCommandBufferAvailable");
    });
    if (cb && s_sigSel && [cb respondsToSelector:s_sigSel]) {
        ((void (*)(id, SEL))objc_msgSend)(cb, s_sigSel);
    }
}

GARNET_INTERNAL BOOL rdna4_ios_writeback_for_queue(VkCommandBuffer cmd, RDNA4Texture *t, BOOL forceSync, BOOL isComputeQueue) {
    if (!t) return YES;
    RDNA4Texture *root = t;
    while (root && root->_parentTex) root = root->_parentTex;
    if (rdna4nc_drop_write(t->_hostReadOnly ? 1 : 0)) {
        return NO;
    }
    if (![t rdna4IsIOS]) {
        RDNA4Texture *bt = root ?: t;
        if ([bt rdna4BufLinear] || [bt rdna4IsTexel]) {
            const BOOL parentRo = bt->_hostReadOnly || (bt->_parentBuf && bt->_parentBuf->_hostReadOnly);
            if ((forceSync || bt->_gpuDirty || t->_gpuDirty) &&
                gm_tex_parent_buf_write_action(bt->_parentBuf != nil,
                                               [bt rdna4BufLinear] ? true : false,
                                               [bt rdna4IsTexel] ? true : false,
                                               parentRo ? true : false) == GM_BUF_TEX_WRITE_DIRECT_BUF) {
                [bt->_parentBuf rdna4NotePreEncodeWrite:YES optimalTex:NO];
            }
            bt->_gpuDirty = NO;
            t->_gpuDirty = NO;
            return YES;
        }
        if (!forceSync && !bt->_gpuDirty && !t->_gpuDirty) {
            return YES;
        }
        VkBuffer parentVk = bt->_parentBuf ? [bt->_parentBuf vkBuffer] : VK_NULL_HANDLE;
        if (!bt->_parentBuf || [bt rdna4IsTexel] || cmd == VK_NULL_HANDLE ||
            bt->_img == VK_NULL_HANDLE || parentVk == VK_NULL_HANDLE ||
            bt->_bufOff >= bt->_parentBuf->_len || !RDNA4R.ok) {
            return YES;
        }
        [bt->_parentBuf rdna4NotePreEncodeWrite:YES optimalTex:NO];
        parentVk = [bt->_parentBuf vkBuffer];
        const RDNA4Fmt *bf = rdna4_fmt(bt->_pf);
        uint32_t bbpp = (bf && bf->bpp) ? bf->bpp : 4u;
        uint32_t bbd = (bf && bf->blockDim) ? bf->blockDim : 1u;
        uint32_t bBlockCols = (uint32_t)((bt->_w + bbd - 1u) / bbd);
        uint32_t browPixels = (bt->_bufBpr >= (NSUInteger)bBlockCols * bbpp)
            ? (uint32_t)((bt->_bufBpr / bbpp) * bbd) : (bBlockCols * bbd);
        VkImageLayout srcLay = rdna4_use_layout(bt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if (isComputeQueue) rdna4_tex_to_compute(cmd, bt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        else rdna4_tex_to(cmd, bt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy bbic = {
            .bufferOffset = [bt->_parentBuf rdna4VkOffset] + (VkDeviceSize)bt->_bufOff,
            .bufferRowLength = browPixels,
            .bufferImageHeight = (uint32_t)(bt->_h ?: 1u),
            .imageSubresource = {
                .aspectMask = bf ? bf->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0u,
                .baseArrayLayer = 0u,
                .layerCount = 1u,
            },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { (uint32_t)(bt->_w ?: 1u), (uint32_t)(bt->_h ?: 1u), 1u },
        };
        if (RDNA4R.coreDev.vk.cmd_copy_image_to_buffer) {
            RDNA4R.coreDev.vk.cmd_copy_image_to_buffer(cmd, bt->_img, srcLay,
                                                       parentVk, 1u, &bbic);
        }
        if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
            VkMemoryBarrier postMb = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = isComputeQueue
                    ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                       VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT |
                       VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT)
                    : (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                       VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                       VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT |
                       VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                       VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT),
            };
            const VkPipelineStageFlags postDst = isComputeQueue
                ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                   VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_HOST_BIT)
                : (VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                   VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT |
                   VK_PIPELINE_STAGE_HOST_BIT);
            RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, postDst,
                0u, 1u, &postMb, 0u, NULL, 0u, NULL);
        } else {
            gm_emit_transfer_to_host_barrier(cmd);
        }
        if (isComputeQueue) rdna4_tex_to_compute(cmd, bt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        else rdna4_tex_to(cmd, bt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        bt->_gpuDirty = NO;
        t->_gpuDirty = NO;
        return YES;
    }
    return [t rdna4IOSLinear] || root->_vsOwned || root->_ioAccelSharedVram;
}

GARNET_INTERNAL BOOL rdna4_ios_record_writeback(VkCommandBuffer cmd, RDNA4Texture *it,
                                               RDNA4Buffer *staging, BOOL isComputeQueue) {
    if (!RDNA4R.ok || cmd == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.cmd_copy_image_to_buffer ||
        !RDNA4R.coreDev.vk.cmd_pipeline_barrier)
        return NO;

    const RDNA4Fmt *f = rdna4_fmt(it->_pf);
    uint32_t bpp = (f && f->bpp) ? f->bpp : 4u;
    uint32_t rowPixels = it->_iosBpr ? (uint32_t)(it->_iosBpr / bpp) : (uint32_t)it->_w;
    VkImageLayout srcLay = rdna4_use_layout(it, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (isComputeQueue) rdna4_tex_to_compute(cmd, it, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    else rdna4_tex_to(cmd, it, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy bic = {
        .bufferOffset = [staging rdna4VkOffset],
        .bufferRowLength = rowPixels,
        .bufferImageHeight = (uint32_t)it->_h,
        .imageSubresource = {
            .aspectMask = [it rdna4CopyAspect],
            .mipLevel = 0u,
            .baseArrayLayer = 0u,
            .layerCount = 1u,
        },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { (uint32_t)(it->_w ?: 1), (uint32_t)(it->_h ?: 1), 1u },
    };
    RDNA4R.coreDev.vk.cmd_copy_image_to_buffer(cmd, it->_img, srcLay, staging->_buf, 1u, &bic);
    gm_emit_transfer_to_host_barrier(cmd);
    if (isComputeQueue) rdna4_tex_to_compute(cmd, it, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    else rdna4_tex_to(cmd, it, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return YES;
}

GARNET_INTERNAL BOOL rdna4_ios_writeback_ex(VkCommandBuffer cmd, RDNA4Texture *t, BOOL forceSync) {
    if (!t) return YES;
    if (rdna4nc_drop_write(t->_hostReadOnly ? 1 : 0)) return NO;
    return rdna4_ios_writeback_for_queue(cmd, t, forceSync, NO);
}

static BOOL gm_cb_publish_iosurface_staging(RDNA4CommandBuffer *cb,
                                             NSMapTable<RDNA4Texture *, GarnetIOSWriteback *> *writes,
                                             BOOL forceSyncPublish) {
    if (!writes || !writes.count) return YES;
    const BOOL syncWaiter = (cb && atomic_load_explicit(&cb->_syncWaiterWaiting, memory_order_acquire)) ? YES : NO;
    const BOOL mustPublish = forceSyncPublish || syncWaiter;
    for (RDNA4Texture *t in writes.keyEnumerator) {
        GarnetIOSWriteback *wb = [writes objectForKey:t];
        if (!wb || !wb->buffer) continue;
        if (!rdna4_ios_publish_staging_gen(t, wb->buffer, wb->gen, mustPublish)) {
            [cb rdna4Fail:rdna4_err(51, @"IOSurface writeback publication failed")];
            return NO;
        }
        if (cb && cb->_iosWritebacks && cb->_iosWritebacks != writes) {
            [cb->_iosWritebacks removeObjectForKey:t];
        }
    }
    [writes removeAllObjects];
    return YES;
}

static void gm_cb_publish_iosurfaces(RDNA4CommandBuffer *cb, NSArray *iow,
                                      NSMapTable<RDNA4Texture *, GarnetIOSWriteback *> *writes) {
    (void)iow;
    (void)writes;
    if (cb) rdna4_ios_end_pending_publish(cb->_core.cb_id);

    /* Keep WindowServer Class-2 idle-flush cadence ticking; _disp surfaces flip directly
     * in VRAM via ioaccel_vram or publish via generic host_import CPU staging above. */
    if (!rdna4_is_ws()) return;
    rdna4_vs_note_submit();
}

static BOOL gm_cb_has_non_ioaccel_ios_write(RDNA4CommandBuffer *cb) {
    if (!cb) return NO;
    if (cb->_hasIOSWritebacks || (cb->_iosWritebacks && cb->_iosWritebacks.count > 0u)) {
        return YES;
    }
    if (!cb->_iow.count) return NO;
    const BOOL isWs = rdna4_is_ws();
    for (RDNA4Texture *t in cb->_iow) {
        RDNA4Texture *root = t;
        while (root && root->_parentTex) root = root->_parentTex;
        if (!root || ![root rdna4IsIOS]) continue;
        if (!root->_ioAccelSharedVram || (isWs && [root rdna4IsDisp])) {
            return YES;
        }
    }
    return NO;
}

static bool gm_cb_hazard_track_enabled(void) {
    static bool s_enabled = true;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        s_enabled = gm_hazard_env_enabled(garnet_getenv("GARNET_HAZARD_TRACK"));
    });
    return s_enabled;
}

static BOOL gm_cb_uc_inflight_enabled(void) {
    static BOOL s_enabled = NO;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        /* WindowServer keeps in-flight IOSurface use-counting unless disabled via kill file;
         * client apps stay at 0 so pre-commit IOSurfaceIsInUse checks never self-deadlock. */
        s_enabled = (rdna4_is_ws() && access("/private/tmp/garnet-nousecount", F_OK) != 0) ? YES : NO;
    });
    return s_enabled;
}

/* Lightweight _MTLCommandQueue shell for Metal 4 command buffers so
 * -[_MTLCommandBuffer initWithQueue:retainedReferences:] receives a valid
 * queue without allocating Vulkan command pools. */
@interface RDNA4MTL4SuperQueue : _MTLCommandQueue {
    id _m4dev;
}
- (instancetype)initWithMetal4Device:(id)dev;
@end

@implementation RDNA4MTL4SuperQueue
- (instancetype)initWithMetal4Device:(id)dev {
    if (!dev) return nil;
    Class qdCls = NSClassFromString(@"MTLCommandQueueDescriptor");
    id qd = qdCls ? [qdCls new] : nil;
    if (qd) {
        [qd setValue:@1 forKey:@"maxCommandBufferCount"];
        self = [super initWithDevice:dev descriptor:qd];
    } else {
        self = [super initWithDevice:dev];
    }
    if (!self) return nil;
    _m4dev = dev;
    return self;
}
- (id)device { return _m4dev; }
@end

static void gm_cb_sync_hic_host_writes(VkCommandBuffer cmd, BOOL isCompute,
                                       uint64_t *syncedGen, BOOL *syncedCompute) {
    if (cmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    const uint64_t curWriteGen = atomic_load_explicit(&RDNA4R.coreDev.hic_host_write_gen,
                                                      memory_order_acquire);
    if (curWriteGen == 0ull) return;
    if (syncedGen && syncedCompute && *syncedCompute == isCompute && curWriteGen <= *syncedGen) {
        return;
    }
    uint64_t gen = 0ull;
    if (gm_vk_cmd_sync_hic_host_writes(&RDNA4R.coreDev, cmd, isCompute ? true : false, &gen) &&
        gen > 0ull) {
        if (syncedGen && (!syncedCompute || *syncedCompute != isCompute || gen > *syncedGen)) {
            *syncedGen = gen;
        }
        if (syncedCompute) *syncedCompute = isCompute;
    }
}

#define GM_RPBUF_POOL_CAP 8u
static pthread_mutex_t       g_rpBufPoolMu = PTHREAD_MUTEX_INITIALIZER;
static gm_render_pass_buf_t *g_rpBufPool[GM_RPBUF_POOL_CAP];
static uint32_t              g_rpBufPoolCount = 0u;

static gm_render_pass_buf_t *gm_rpbuf_take(void) {
    gm_render_pass_buf_t *pb = NULL;
    pthread_mutex_lock(&g_rpBufPoolMu);
    if (g_rpBufPoolCount > 0u) {
        pb = g_rpBufPool[--g_rpBufPoolCount];
    }
    pthread_mutex_unlock(&g_rpBufPoolMu);
    if (pb) {
        memset(pb, 0, sizeof(*pb));
        return pb;
    }
    return (gm_render_pass_buf_t *)calloc(1u, sizeof(gm_render_pass_buf_t));
}

static void gm_rpbuf_give(gm_render_pass_buf_t *pb) {
    if (!pb) return;
    pthread_mutex_lock(&g_rpBufPoolMu);
    if (g_rpBufPoolCount < GM_RPBUF_POOL_CAP) {
        g_rpBufPool[g_rpBufPoolCount++] = pb;
        pb = NULL;
    }
    pthread_mutex_unlock(&g_rpBufPoolMu);
    if (pb) free(pb);
}

@implementation RDNA4CommandBuffer {
    NSMutableArray *_ucSurfaces;
    NSMutableArray *_internalCompletedHandlers;
    BOOL _eventSegmentsTracked;
    uint64_t _hicSyncedGen;
    BOOL _hicSyncedCompute;
    uint64_t _dbRecToken;
    gm_render_pass_buf_t *_renderPassBuf;
    BOOL _renderPassBufInUse;
    RDNA4RenderScratch *_renderScratch;
    BOOL _renderScratchInUse;
    BOOL _pendingTailIOSWritebackPublish;
    NSMutableArray<RDNA4Texture *> *_ioAccelSyncedTextures;
    NSMutableArray<RDNA4Texture *> *_ioAccelWriteSyncedTextures;
    NSMutableArray<RDNA4Texture *> *_ioAccelReadTextures;
    NSMutableArray<RDNA4Texture *> *_ioAccelWrittenTextures;
    BOOL _ioAccelSharedWritesPublished;
    NSMutableArray *_committedSharedSignals;
    gm_pm4_blit_cb_sync_t _pm4BlitSync;
}

+ (void)load {
    const char *n[] = { "MTLCommandBuffer", "MTLCommandBufferSPI" };
    rdna4_add_protocols(self, n, 2u, "RDNA4CommandBuffer");
}

static inline void gm_cb_begin_encode_tracking(RDNA4CommandBuffer *cb) {
    if (!cb) return;
    if (!atomic_exchange_explicit(&cb->_activeEncodeTracked, true, memory_order_acq_rel)) {
        gm_memory_pool_encode_cb_begin(&RDNA4P.core);
    }
}

static void gm_cb_retain_unresolved(id obj) {
    if (!obj) return;
    static NSMutableArray *g_unresolvedCbs = nil;
    static pthread_mutex_t g_uMu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&g_uMu);
    if (!g_unresolvedCbs) g_unresolvedCbs = [NSMutableArray array];
    [g_unresolvedCbs addObject:obj];
    pthread_mutex_unlock(&g_uMu);
}

static void gm_cb_handle_unresolved_ios_timeout(RDNA4CommandBuffer *cb, VkResult fault) {
    if (!cb) return;
    cb->_gpuRetireUnresolved = YES;
    bool seqnoHung = false, seqnoPoisoned = false;
    if (RDNA4R.seqnoPage.attached) {
        (void)gm_seqno_page_is_faulted(&RDNA4R.seqnoPage, &seqnoHung, &seqnoPoisoned);
    }
    const bool alreadyQuarantined =
        gm_vk_is_quarantined(&RDNA4R.coreDev) || (fault == VK_ERROR_DEVICE_LOST);
    if (gm_cb_should_quarantine_device_on_ios_timeout(alreadyQuarantined,
                                                      RDNA4R.seqnoPage.attached,
                                                      seqnoHung)) {
        rdna4_quarantine(cb, (fault == VK_ERROR_DEVICE_LOST) ? fault : VK_ERROR_DEVICE_LOST);
    } else {
        gm_cb_retain_unresolved(cb);
    }
}

static inline void gm_cb_end_encode_tracking(RDNA4CommandBuffer *cb, BOOL abandoned) {
    if (!cb) return;
    if (atomic_exchange_explicit(&cb->_activeEncodeTracked, false, memory_order_acq_rel)) {
        gm_memory_pool_encode_cb_end(&RDNA4P.core, abandoned ? true : false);
    }
}

static inline dispatch_queue_t gm_cb_submit_qos_queue(void) {
    if (rdna4_is_ws()) {
        return dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
    }
    gm_cb_frame_pacing_ensure_init();
    return dispatch_get_global_queue(
        g_cbGameModeEnabled ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_USER_INITIATED, 0);
}

- (instancetype)initWithQueue:(RDNA4CommandQueue *)q retainedReferences:(BOOL)retained {
    self = [super initWithQueue:q retainedReferences:retained];
    if (!self) return nil;
    atomic_init(&_activeEncodeTracked, false);
    atomic_init(&_eventSegmentsSubmitted, false);
    atomic_init(&_timelineRetireResult, 0);
    gm_cb_begin_encode_tracking(self);
    _q = q;
    _dev = q ? [q device] : nil;
    _retainedRefs = retained;
    _iow = [NSMutableArray array];
    _retained = [NSMutableArray array];
    _scheduledHandlers = [NSMutableArray array];
    _completedHandlers = [NSMutableArray array];
    _presentDrawables = [NSMutableArray array];
    _pendingEventSignals = [NSMutableArray array];
    _pendingEventWaits = [NSMutableArray array];
    _pendingSyncDemote = [NSMutableArray array];
    pthread_mutex_init(&_retireMu, NULL);
    pthread_cond_init(&_retireCond, NULL);
    _deferredFbs = [NSMutableArray array];
    _deferredRps = [NSMutableArray array];
    _deferredQueryPools = [NSMutableArray array];
    _residencySnaps = [NSMutableArray array];
    _extraSegCmds = [NSMutableArray array];
    _extraSegPools = [NSMutableArray array];
    _linearInitTextures = [NSMutableArray array];
    _eventDirty = [NSMutableArray array];
    _eventFlushed = [NSMutableSet set];
    _fenceUpdates = [NSMutableArray array];
    _fenceWaits = [NSMutableArray array];
    _argumentIntents = [NSMutableArray array];
    _argumentSummaryAttempts = [NSMutableArray array];
    gm_cb_seg_queue_init(&_segQueue);
    gm_pm4_blit_cb_sync_init(&_pm4BlitSync);
    gm_cb_res_sync_init(&_resSyncList);
    gm_hazard_init(&_hazard, gm_cb_hazard_track_enabled());
    gm_cb_state_init(&_core, rdna4_resource_uid(NULL), VK_NULL_HANDLE);
    gm_bytes_ring_init(&_bytesRing, RDNA4R.bytesPool.initialized ? &RDNA4R.bytesPool : NULL);
    if (q) {
        NSArray<RDNA4ResidencySnapshot *> *snaps = [q rdna4ResidencySnapshots];
        for (RDNA4ResidencySnapshot *s in snaps) {
            [_residencySnaps addObject:s];
            gm_residency_attach_to_cb(&s->_core, &_core);
        }
    }
    return self;
}

- (instancetype)initWithQueue:(RDNA4CommandQueue *)q {
    return [self initWithQueue:q retainedReferences:YES];
}

- (void)rdna4NoteIOSPlaneWriter:(RDNA4Texture *)tex GM_OBJC_DIRECT {
    if (!tex) return;
    RDNA4Texture *root = tex;
    while (root->_parentTex) root = root->_parentTex;
    if (!root->_ios || root->_iosId == 0u || root->_ioAccelSharedVram || root->_vsOwned || root->_iosLinear)
        return;
    const uint64_t key = gm_ios_plane_alias_key(root->_iosId, (uint32_t)root->_iosPlane);
    if (key == 0ull) return;
    if (!_iosPlaneWriters) _iosPlaneWriters = [NSMapTable strongToStrongObjectsMapTable];
    if (!_iosPlaneWriterSeq) _iosPlaneWriterSeq = [NSMapTable strongToStrongObjectsMapTable];
    _iosPlaneWriteSeq++;
    if (_iosPlaneWriteSeq == 0ull) _iosPlaneWriteSeq = 1ull;
    [_iosPlaneWriters setObject:root forKey:@(key)];
    [_iosPlaneWriterSeq setObject:@(_iosPlaneWriteSeq) forKey:@(key)];
}

- (RDNA4Texture *)rdna4IOSPlaneWriterFor:(RDNA4Texture *)tex GM_OBJC_DIRECT {
    if (!tex || !_iosPlaneWriters) return nil;
    RDNA4Texture *root = tex;
    while (root->_parentTex) root = root->_parentTex;
    if (!root->_ios || root->_iosId == 0u || root->_ioAccelSharedVram || root->_vsOwned || root->_iosLinear)
        return nil;
    const uint64_t key = gm_ios_plane_alias_key(root->_iosId, (uint32_t)root->_iosPlane);
    if (key == 0ull) return nil;
    RDNA4Texture *w = [_iosPlaneWriters objectForKey:@(key)];
    return (w == root) ? nil : w;
}

- (BOOL)rdna4IOSPlaneAliasSeqPendingFor:(RDNA4Texture *)tex GM_OBJC_DIRECT {
    RDNA4Texture *writer = [self rdna4IOSPlaneWriterFor:tex];
    if (!writer || !_iosPlaneWriterSeq) return NO;
    RDNA4Texture *root = tex;
    while (root->_parentTex) root = root->_parentTex;
    const uint64_t key = gm_ios_plane_alias_key(root->_iosId, (uint32_t)root->_iosPlane);
    NSNumber *wseq = [_iosPlaneWriterSeq objectForKey:@(key)];
    if (!wseq) return NO;
    NSNumber *rseq = _iosPlaneReaderSeq ? [_iosPlaneReaderSeq objectForKey:root] : nil;
    return !rseq || [rseq unsignedLongLongValue] < [wseq unsignedLongLongValue];
}

- (void)rdna4MarkIOSPlaneAliasCopiedFor:(RDNA4Texture *)tex GM_OBJC_DIRECT {
    if (!tex) return;
    RDNA4Texture *root = tex;
    while (root->_parentTex) root = root->_parentTex;
    if (!root->_ios || root->_iosId == 0u || !_iosPlaneWriterSeq) return;
    const uint64_t key = gm_ios_plane_alias_key(root->_iosId, (uint32_t)root->_iosPlane);
    if (key == 0ull) return;
    NSNumber *wseq = [_iosPlaneWriterSeq objectForKey:@(key)];
    if (!wseq) return;
    if (!_iosPlaneReaderSeq) _iosPlaneReaderSeq = [NSMapTable strongToStrongObjectsMapTable];
    [_iosPlaneReaderSeq setObject:wseq forKey:root];
}

- (gm_render_pass_buf_t *)rdna4AcquireRenderPassBuf:(BOOL *)ownedOut GM_OBJC_DIRECT {
    if (!_renderPassBufInUse) {
        if (!_renderPassBuf) {
            _renderPassBuf = gm_rpbuf_take();
        } else {
            memset(_renderPassBuf, 0, sizeof(*_renderPassBuf));
        }
        if (_renderPassBuf) {
            _renderPassBufInUse = YES;
            if (ownedOut) *ownedOut = NO;
            return _renderPassBuf;
        }
    }
    gm_render_pass_buf_t *pb = gm_rpbuf_take();
    if (ownedOut) *ownedOut = (pb != NULL);
    return pb;
}

- (void)rdna4ReleaseRenderPassBuf:(gm_render_pass_buf_t *)pb owned:(BOOL)owned GM_OBJC_DIRECT {
    if (!pb) return;
    if (!owned && pb == _renderPassBuf) {
        _renderPassBufInUse = NO;
        return;
    }
    gm_rpbuf_give(pb);
}

- (RDNA4RenderScratch *)rdna4AcquireRenderScratch:(BOOL *)ownedOut {
    if (!_renderScratchInUse) {
        if (!_renderScratch) {
            _renderScratch = (RDNA4RenderScratch *)calloc(1u, sizeof(RDNA4RenderScratch));
        } else {
            memset(_renderScratch, 0, sizeof(*_renderScratch));
        }
        if (_renderScratch) {
            _renderScratchInUse = YES;
            if (ownedOut) *ownedOut = NO;
            return _renderScratch;
        }
    }
    RDNA4RenderScratch *sc = (RDNA4RenderScratch *)calloc(1u, sizeof(RDNA4RenderScratch));
    if (ownedOut) *ownedOut = (sc != NULL);
    return sc;
}

- (void)rdna4ReleaseRenderScratch:(RDNA4RenderScratch *)sc owned:(BOOL)owned {
    if (!sc) return;
    if (!owned && sc == _renderScratch) {
        _renderScratchInUse = NO;
        return;
    }
    free(sc);
}

- (void)dealloc {
    if (_enqueueGate) {
        // Enqueued but never committed: give up the place, still in order with the buffers before it.
        dispatch_group_t gate = _enqueueGate;
        if (_enqueuePrior)
            dispatch_group_notify(_enqueuePrior, gm_cb_submit_qos_queue(), ^{ dispatch_group_leave(gate); });
        else
            dispatch_group_leave(gate);
    }
    [self rdna4ReleaseCommittedSharedSignals];
    [self rdna4PoolDone];
    gm_cb_res_sync_destroy(&_resSyncList);
    gm_hazard_destroy(&_hazard);
    if (_renderPassBuf && !_renderPassBufInUse) {
        gm_rpbuf_give(_renderPassBuf);
        _renderPassBuf = NULL;
    }
    if (_renderScratch && !_renderScratchInUse) {
        free(_renderScratch);
        _renderScratch = NULL;
    }
    gm_cb_seg_queue_destroy(&_segQueue);
    gm_cb_state_destroy(&_core);
    pthread_cond_destroy(&_retireCond);
    pthread_mutex_destroy(&_retireMu);
}

- (id)device { return _dev; }
- (id)commandQueue { return _q; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (BOOL)retainedReferences { return _retainedRefs; }
- (NSUInteger)protectionOptions { return _protectionOptions; }
- (void)setProtectionOptions:(NSUInteger)opts { _protectionOptions = opts; }
- (VkCommandBuffer)vk {
    if (!_committed && !atomic_load_explicit(&_heldOnQueue, memory_order_acquire) &&
        !_ended && !_recording && _vk == VK_NULL_HANDLE) {
        (void)[self rdna4EnsureRecording];
    }
    return _vk;
}
static inline void gm_cb_flush_if_held(RDNA4CommandBuffer *cb) {
    if (!cb) return;
    if (gm_cb_commit_and_hold_should_flush_on_query(
            atomic_load_explicit(&cb->_heldOnQueue, memory_order_acquire)) &&
        cb->_q) {
        [cb->_q rdna4FlushHeldCommandBuffers];
    }
}
- (NSError *)error {
    gm_cb_flush_if_held(self);
    return _encErr;
}
- (MTLCommandBufferStatus)status {
    gm_cb_flush_if_held(self);
    return (MTLCommandBufferStatus)atomic_load_explicit(&_core.status, memory_order_acquire);
}
- (CFTimeInterval)kernelStartTime {
    gm_cb_flush_if_held(self);
    return _kernelStart;
}
- (CFTimeInterval)kernelEndTime {
    gm_cb_flush_if_held(self);
    return _kernelEnd;
}
- (CFTimeInterval)GPUStartTime {
    gm_cb_flush_if_held(self);
    return _gpuStart;
}
- (CFTimeInterval)GPUEndTime {
    gm_cb_flush_if_held(self);
    return _gpuEnd;
}

- (BOOL)rdna4EnsureRecording {
    if (_encErr) return NO;
    if (_recording && _vk != VK_NULL_HANDLE) return YES;
    if (!_q || !RDNA4R.ok) return NO;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = [_q rdna4AllocCmdFromPool:&pool compute:_core.uses_compute_queue ? YES : NO];
    if (cmd == VK_NULL_HANDLE) {
        [self rdna4Fail:rdna4_err(49, @"failed to allocate VkCommandBuffer")];
        return NO;
    }
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (RDNA4R.coreDev.vk.begin_command_buffer &&
        RDNA4R.coreDev.vk.begin_command_buffer(cmd, &bi) != VK_SUCCESS) {
        [_q rdna4FreeCmd:cmd pool:pool];
        [self rdna4Fail:rdna4_err(49, @"vkBeginCommandBuffer failed")];
        return NO;
    }
    _vk = cmd;
    _pool = pool;
    _core.vk_cmd = cmd;
    _recording = YES;
    if (_dbRecToken == 0ull) {
        _dbRecToken = gm_db_begin_recording(&RDNA4R.descBufMgr);
    }
    gm_cb_sync_hic_host_writes(cmd, _core.uses_compute_queue ? YES : NO,
                               &_hicSyncedGen, &_hicSyncedCompute);
    [self rdna4FlushPM4BlitPostBarrierIfNeeded];
    gm_pm4_blit_cb_note_radv_work(&_pm4BlitSync);
    return YES;
}

- (BOOL)rdna4TrySwitchToComputeQueue {
    if (!RDNA4R.ok || !RDNA4R.asyncComputeOn || !_q || _isMetal4 ||
        _committed || atomic_load_explicit(&_heldOnQueue, memory_order_acquire) ||
        _ended || _encErr)
        return NO;
    if (_q->_compPool == VK_NULL_HANDLE || RDNA4R.coreDev.compute_q == VK_NULL_HANDLE)
        return NO;
    if ([_q rdna4QueuePrefersGfx]) return NO;
    const int hasEvents = (_eventSegments.count > 0u || _pendingEventWaits.count > 0u || _pendingEventSignals.count > 0u) ? 1 : 0;
    const int hasSync = (_fenceWaits.count > 0u || _fenceUpdates.count > 0u) ? 1 : 0;
    const int hasWork = (_hasWork || _core.segment_work_mask != 0u || _segQueue.has_pm4) ? 1 : 0;
    if (!garnet_async_compute_can_switch_segment(
            RDNA4R.asyncComputeOn ? 1 : 0,
            rdna4_is_ws() ? 1 : 0,
            1u,
            _ended ? 1 : 0,
            _core.uses_compute_queue ? 1 : 0,
            hasWork,
            hasEvents,
            hasSync,
            _argumentIntents.count ? 1 : 0,
            _iow.count ? 1 : 0,
            0)) {
        return NO;
    }
    VkCommandPool compPool = VK_NULL_HANDLE;
    VkCommandBuffer compVk = [_q rdna4AllocCmdFromPool:&compPool compute:YES];
    if (compVk == VK_NULL_HANDLE || compPool != _q->_compPool) {
        if (compVk != VK_NULL_HANDLE) [_q rdna4FreeCmd:compVk pool:compPool];
        return NO;
    }
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (RDNA4R.coreDev.vk.begin_command_buffer &&
        RDNA4R.coreDev.vk.begin_command_buffer(compVk, &bi) != VK_SUCCESS) {
        [_q rdna4FreeCmd:compVk pool:compPool];
        return NO;
    }
    if (_vk != VK_NULL_HANDLE) {
        VkResult er = VK_SUCCESS;
        if (_recording && RDNA4R.coreDev.vk.end_command_buffer) {
            er = RDNA4R.coreDev.vk.end_command_buffer(_vk);
        }
        [_q rdna4FreeCmd:_vk pool:_pool];
        if (er != VK_SUCCESS) {
            [_q rdna4FreeCmd:compVk pool:compPool];
            _vk = VK_NULL_HANDLE;
            _pool = VK_NULL_HANDLE;
            _core.vk_cmd = VK_NULL_HANDLE;
            _recording = NO;
            [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer(compute switch) failed: %d", er])];
            return NO;
        }
    }
    _vk = compVk;
    _pool = compPool;
    _core.vk_cmd = compVk;
    _core.uses_compute_queue = true;
    _recording = YES;
    _dbRingsBound = NO;
    if (_dbRecToken == 0ull) {
        _dbRecToken = gm_db_begin_recording(&RDNA4R.descBufMgr);
    }
    _hicSyncedGen = 0ull;
    gm_cb_sync_hic_host_writes(compVk, YES, &_hicSyncedGen, &_hicSyncedCompute);
    return YES;
}

- (void)rdna4PrepareBlitSegment {
    if (!_q || _isMetal4) return;
    const int curComp = _core.uses_compute_queue ? 1 : 0;
    const int lastComp = [_q rdna4OrderLastWasCompute] ? 1 : 0;
    const int prefGfx = [_q rdna4QueuePrefersGfx] ? 1 : 0;
    if (garnet_async_compute_blit_try_compute(curComp, lastComp, prefGfx)) {
        (void)[self rdna4TrySwitchToComputeQueue];
    }
}

- (void)rdna4EnsureGfxSegment {
    if (_q) [_q rdna4MarkQueueUsedGfx];
    if (!_core.uses_compute_queue || _isMetal4 || _committed ||
        atomic_load_explicit(&_heldOnQueue, memory_order_acquire) || _ended || _encErr) return;
    const BOOL pristine = !_hasWork && _core.segment_work_mask == 0u &&
                          _eventSegments.count == 0u && _fenceWaits.count == 0u &&
                          _fenceUpdates.count == 0u && _argumentIntents.count == 0u &&
                          _iow.count == 0u;
    if (pristine && _q) {
        VkCommandPool gfxPool = VK_NULL_HANDLE;
        VkCommandBuffer gfxVk = [_q rdna4AllocCmdFromPool:&gfxPool compute:NO];
        if (gfxVk != VK_NULL_HANDLE) {
            VkCommandBufferBeginInfo bi = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            };
            if (!RDNA4R.coreDev.vk.begin_command_buffer ||
                RDNA4R.coreDev.vk.begin_command_buffer(gfxVk, &bi) == VK_SUCCESS) {
                if (_vk != VK_NULL_HANDLE) {
                    VkResult er = VK_SUCCESS;
                    if (_recording && RDNA4R.coreDev.vk.end_command_buffer) {
                        er = RDNA4R.coreDev.vk.end_command_buffer(_vk);
                    }
                    [_q rdna4FreeCmd:_vk pool:_pool];
                    if (er != VK_SUCCESS) {
                        [_q rdna4FreeCmd:gfxVk pool:gfxPool];
                        _vk = VK_NULL_HANDLE;
                        _pool = VK_NULL_HANDLE;
                        _core.vk_cmd = VK_NULL_HANDLE;
                        _recording = NO;
                        [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer(gfx switch) failed: %d", er])];
                        return;
                    }
                }
                _vk = gfxVk;
                _pool = gfxPool;
                _core.vk_cmd = gfxVk;
                _core.uses_compute_queue = false;
                _recording = YES;
                _dbRingsBound = NO;
                if (_dbRecToken == 0ull) {
                    _dbRecToken = gm_db_begin_recording(&RDNA4R.descBufMgr);
                }
                _hicSyncedGen = 0ull;
                gm_cb_sync_hic_host_writes(gfxVk, NO, &_hicSyncedGen, &_hicSyncedCompute);
                return;
            }
            [_q rdna4FreeCmd:gfxVk pool:gfxPool];
        }
    }
    /* Non-pristine compute segment followed by GFX work: seal compute work into an ordered
     * segment and open a fresh GFX segment so Metal encoder order stays intact. */
    RDNA4CommandSegment *seg = [self rdna4EnsureEventSegment];
    seg->_isCompute = YES;
    if (![self rdna4SealCurrentEventSegment]) return;
    _core.uses_compute_queue = false;
    _curSegment = [RDNA4CommandSegment new];
    [_eventSegments addObject:_curSegment];
}

- (BOOL)rdna4QueuePM4IB:(const uint32_t *)ibDw length:(uint32_t)lenDw
                   hwIp:(uint32_t)hwIp ctxId:(uint32_t)ctxId isKgq:(BOOL)isKgq {
    if (!ibDw || lenDw == 0u || _encErr || _eventSegments.count > 0u) return NO;
    /* A fresh compute/blit CB on the async compute queue sets _hasWork=YES before encoding any
     * RADV Vulkan commands. Never call rdna4EnsureGfxSegment there: it would see !_hasWork==false,
     * convert the empty compute _vk into _eventSegments (dropping the PM4 IB), and pollute _q with
     * rdna4MarkQueueUsedGfx. Discard an empty compute _vk cleanly instead; refuse only if RADV
     * compute work was already recorded into _vk (callers guard before encoding PM4). */
    if (_core.uses_compute_queue) {
        if (_core.segment_work_mask != 0u) return NO;
        VkResult er = VK_SUCCESS;
        if (_vk != VK_NULL_HANDLE) {
            if (_recording && RDNA4R.ok && RDNA4R.coreDev.vk.end_command_buffer) {
                er = RDNA4R.coreDev.vk.end_command_buffer(_vk);
            }
            if (_q) [_q rdna4FreeCmd:_vk pool:_pool];
            _vk = VK_NULL_HANDLE;
            _pool = VK_NULL_HANDLE;
            _core.vk_cmd = VK_NULL_HANDLE;
            _recording = NO;
            _ended = NO;
            _dbRingsBound = NO;
        }
        _core.uses_compute_queue = false;
        if (er != VK_SUCCESS) {
            [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer(discard compute) failed: %d", er])];
            return NO;
        }
    }
    /* If prior RADV commands were recorded into _vk, close that RADV sub-CB into an
     * ordered segment so [cb commit] executes RADV -> wait -> PM4 -> wait -> RADV strictly
     * in Metal encoder order (and an uncommitted CB executes nothing on the GPU). */
    if (_recording && _vk != VK_NULL_HANDLE) {
        if (RDNA4R.ok && RDNA4R.coreDev.vk.end_command_buffer) {
            VkResult er = RDNA4R.coreDev.vk.end_command_buffer(_vk);
            if (er != VK_SUCCESS) {
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer split failed: %d", er])];
                return NO;
            }
        }
        if (!gm_cb_seg_push_radv(&_segQueue, _vk)) {
            [self rdna4Fail:rdna4_err(52, @"failed to enqueue RADV command segment")];
            return NO;
        }
        [_extraSegCmds addObject:[NSValue valueWithPointer:(void *)(uintptr_t)_vk]];
        [_extraSegPools addObject:[NSValue valueWithPointer:(void *)(uintptr_t)_pool]];
        _vk = VK_NULL_HANDLE;
        _pool = VK_NULL_HANDLE;
        _core.vk_cmd = VK_NULL_HANDLE;
        _recording = NO;
        _ended = NO;
        _dbRingsBound = NO;
    }
    return gm_cb_seg_push_pm4(&_segQueue, ibDw, lenDw, hwIp, ctxId, isKgq ? true : false) ? YES : NO;
}

- (gm_pm4_status_t)rdna4NotePM4BlitEnter:(gm_pm4_blit_encoder_t *)enc {
    if (!enc) return GM_PM4_ERR_INVALID_ARG;
    if ((_recording && _vk != VK_NULL_HANDLE) || _hasWork || _core.segment_work_mask != 0u) {
        gm_pm4_blit_cb_note_radv_work(&_pm4BlitSync);
    }
    return gm_pm4_blit_cb_enter_pm4(&_pm4BlitSync, enc);
}

- (void)rdna4NotePM4BlitWrite {
    gm_pm4_blit_cb_note_pm4_write(&_pm4BlitSync);
    _hasWork = YES;
}

- (gm_pm4_status_t)rdna4LeavePM4Blit:(gm_pm4_blit_encoder_t *)enc {
    if (!enc) return GM_PM4_ERR_INVALID_ARG;
    gm_pm4_status_t st = gm_pm4_blit_cb_leave_pm4_for_radv(
        &_pm4BlitSync, enc, false, 0ull, 0ull, false);
    if (st == GM_PM4_OK) {
        _pendingBarrierMask |= GARNET_SEG_DIRTY_TRANSFER;
        _pendingIndirectBarrierMask |= GARNET_SEG_DIRTY_TRANSFER;
        gm_hazard_on_barrier(&_hazard, true);
        gm_hazard_mark_indirect_saturated(&_hazard);
    }
    return st;
}

- (void)rdna4FlushPM4BlitPostBarrierIfNeeded {
    if (_vk == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (!gm_pm4_blit_cb_consume_radv_post_barrier(&_pm4BlitSync)) return;
    if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
        VkMemoryBarrier mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        const VkPipelineStageFlags dstStage = _core.uses_compute_queue
            ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
               VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
            : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
            _vk, VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage,
            0u, 1u, &mb, 0u, NULL, 0u, NULL);
    }
    _pendingBarrierMask &= ~GARNET_SEG_DIRTY_TRANSFER;
    _pendingIndirectBarrierMask &= ~GARNET_SEG_DIRTY_TRANSFER;
    gm_hazard_on_barrier(&_hazard, true);
}

- (void)rdna4DeferFramebuffer:(VkFramebuffer)fb renderPass:(VkRenderPass)rp {
    if (fb != VK_NULL_HANDLE) [_deferredFbs addObject:[NSValue valueWithPointer:(void *)(uintptr_t)fb]];
    if (rp != VK_NULL_HANDLE) [_deferredRps addObject:[NSValue valueWithPointer:(void *)(uintptr_t)rp]];
}

- (void)rdna4DeferQueryPool:(VkQueryPool)qp {
    if (qp != VK_NULL_HANDLE) [_deferredQueryPools addObject:[NSValue valueWithPointer:(void *)(uintptr_t)qp]];
}

- (void)rdna4Fail:(id)err {
    if (!_encErr) {
        if ([err isKindOfClass:NSError.class]) _encErr = (NSError *)err;
        else if ([err isKindOfClass:NSString.class]) _encErr = rdna4_err(50, (NSString *)err);
        else _encErr = rdna4_err(50, @"command buffer failed");
    }
    gm_cb_fail(&_core, (int)_encErr.code);
}

static inline void gm_cb_track_heap_res(RDNA4CommandBuffer *cb, id obj) {
    if (!cb || !obj) return;
    if ([obj isKindOfClass:RDNA4Buffer.class]) {
        RDNA4Buffer *b = (RDNA4Buffer *)obj;
        if (b->_hpHeap) {
            __atomic_fetch_add(&b->_hpEncodeRefs, 1u, __ATOMIC_SEQ_CST);
            if (!cb->_heapRetained) cb->_heapRetained = [NSMutableArray array];
            [cb->_heapRetained addObject:b];
        }
    } else if ([obj isKindOfClass:RDNA4Texture.class]) {
        RDNA4Texture *t = (RDNA4Texture *)obj;
        for (int depth = 0; t && t->_parentTex && depth < 16; ++depth) {
            t = t->_parentTex;
        }
        if (t && t->_hpHeap) {
            __atomic_fetch_add(&t->_hpEncodeRefs, 1u, __ATOMIC_SEQ_CST);
            if (!cb->_heapRetained) cb->_heapRetained = [NSMutableArray array];
            [cb->_heapRetained addObject:t];
        } else if (t && t->_parentBuf && t->_parentBuf->_hpHeap) {
            RDNA4Buffer *b = t->_parentBuf;
            __atomic_fetch_add(&b->_hpEncodeRefs, 1u, __ATOMIC_SEQ_CST);
            if (!cb->_heapRetained) cb->_heapRetained = [NSMutableArray array];
            [cb->_heapRetained addObject:b];
        }
    }
}

static inline void gm_cb_track_res_sync(RDNA4CommandBuffer *cb, id obj, BOOL isWrite) {
    if (!cb || !obj) return;
    if ([obj isKindOfClass:RDNA4Buffer.class]) {
        RDNA4Buffer *b = (RDNA4Buffer *)obj;
        if (b->_isRingChunk) return;
        const bool wr = isWrite || !b->_hostReadOnly;
        (void)gm_cb_res_sync_note(&cb->_resSyncList, &b->_resSync, wr);
    } else if ([obj isKindOfClass:RDNA4Texture.class]) {
        RDNA4Texture *root = (RDNA4Texture *)obj;
        while (root->_parentTex) root = root->_parentTex;
        (void)gm_cb_res_sync_note(&cb->_resSyncList, &root->_resSync, isWrite ? true : false);
        const BOOL parentRo = root->_hostReadOnly || (root->_parentBuf && root->_parentBuf->_hostReadOnly);
        if (isWrite && root->_parentBuf &&
            gm_tex_parent_buf_write_action(true,
                                           [root rdna4BufLinear] ? true : false,
                                           [root rdna4IsTexel] ? true : false,
                                           parentRo ? true : false) == GM_BUF_TEX_WRITE_DIRECT_BUF) {
            (void)gm_cb_res_sync_note(&cb->_resSyncList, &root->_parentBuf->_resSync, true);
        }
    }
}

- (void)rdna4Retain:(id)obj {
    if (!obj) return;
    gm_cb_track_heap_res(self, obj);
    [_retained addObject:obj];
    gm_cb_track_res_sync(self, obj, NO);
}

- (void)rdna4TrackResourceWrite:(id)obj {
    if (!obj) return;
    gm_cb_track_heap_res(self, obj);
    [_retained addObject:obj];
    gm_cb_track_res_sync(self, obj, YES);
}

- (void)rdna4SyncIOAccelSharedTexture:(RDNA4Texture *)root skipPageon:(BOOL)skipPageon forWrite:(BOOL)forWrite GM_OBJC_DIRECT {
    if (!root || !root->_ioAccelSharedVram || !root->_ios) return;
    if (!_ioAccelSyncedTextures) _ioAccelSyncedTextures = [NSMutableArray array];
    const BOOL alreadySynced = ([_ioAccelSyncedTextures indexOfObjectIdenticalTo:root] != NSNotFound);
    if (forWrite) {
        if (!_ioAccelWriteSyncedTextures) _ioAccelWriteSyncedTextures = [NSMutableArray array];
        if ([_ioAccelWriteSyncedTextures indexOfObjectIdenticalTo:root] != NSNotFound) return;
        [_ioAccelWriteSyncedTextures addObject:root];
        if (!alreadySynced) [_ioAccelSyncedTextures addObject:root];
    } else {
        if (alreadySynced) return;
        [_ioAccelSyncedTextures addObject:root];
    }
    if (gm_ioaccel_should_resync_at_submit(root->_ioAccelSharedVram ? true : false,
                                           root->_ios != NULL,
                                           !skipPageon)) {
        if (!_ioAccelReadTextures) _ioAccelReadTextures = [NSMutableArray array];
        if ([_ioAccelReadTextures indexOfObjectIdenticalTo:root] == NSNotFound) {
            [_ioAccelReadTextures addObject:root];
        }
    }
    VkSemaphore wsem = VK_NULL_HANDLE;
    uint64_t wval = 0ull;
    BOOL didPageon = NO;
    BOOL externalWrite = NO;
    (void)rdna4_ioaccel_res_sync_seed_flags(root, skipPageon, forWrite, &wsem, &wval, &didPageon, &externalWrite);
    if (externalWrite) {
        root->_writtenDirty = YES;
        gm_ioaccel_vram_note_tex_written(root);
    }
    if (didPageon) {
        atomic_store_explicit(&root->_hicHostDirty, true, memory_order_release);
    }
    if (wsem != VK_NULL_HANDLE && wval != 0ull) {
        [self rdna4AddExternalTimelineWait:wsem
                                     value:wval
                                     stage:VK_PIPELINE_STAGE_ALL_COMMANDS_BIT];
    }
}

- (void)rdna4SyncIOAccelSharedTexture:(RDNA4Texture *)root skipPageon:(BOOL)skipPageon GM_OBJC_DIRECT {
    [self rdna4SyncIOAccelSharedTexture:root skipPageon:skipPageon forWrite:NO];
}

- (void)rdna4SyncIOAccelSharedTexture:(RDNA4Texture *)root GM_OBJC_DIRECT {
    [self rdna4SyncIOAccelSharedTexture:root skipPageon:NO forWrite:NO];
}

- (BOOL)rdna4PublishIOAccelSharedWritesWithSyncobj:(uint32_t)syncobjHandle
                                        fenceValue:(uint64_t)fenceValue GM_OBJC_DIRECT {
    if (!_ioAccelWrittenTextures.count || _ioAccelSharedWritesPublished) return YES;
    BOOL allOk = YES;
    for (RDNA4Texture *root in _ioAccelWrittenTextures) {
        if (!rdna4_ioaccel_res_publish_write(root, syncobjHandle, fenceValue)) {
            allOk = NO;
        }
    }
    if (allOk) _ioAccelSharedWritesPublished = YES;
    return allOk;
}

- (void)rdna4PublishMidChainIOAccelWritesWithSyncobj:(uint32_t)syncobjHandle
                                          fenceValue:(uint64_t)fenceValue GM_OBJC_DIRECT {
    if (!_ioAccelWrittenTextures.count || syncobjHandle == 0u || fenceValue == 0ull) return;
    for (RDNA4Texture *root in _ioAccelWrittenTextures) {
        (void)rdna4_ioaccel_res_publish_write(root, syncobjHandle, fenceValue);
    }
}

- (void)rdna4ResyncIOAccelSharedTexturesBeforeSubmit:(BOOL)forceAll GM_OBJC_DIRECT {
    if (!_ioAccelReadTextures.count) return;
    BOOL anyDidPageon = NO;
    for (RDNA4Texture *root in _ioAccelReadTextures) {
        if (!gm_ioaccel_should_resync_at_submit(root && root->_ioAccelSharedVram ? true : false,
                                                root && root->_ios != NULL,
                                                true)) {
            continue;
        }
        if (!forceAll) {
            const uint32_t curSeed = (uint32_t)IOSurfaceGetSeed(root->_ios);
            const uint32_t prevSeed = atomic_load_explicit(&root->_iosLastSeed, memory_order_acquire);
            if (!gm_ioaccel_should_resync_nonsegmented_submit(false, curSeed, prevSeed)) {
                continue;
            }
        }
        VkSemaphore wsem = VK_NULL_HANDLE;
        uint64_t wval = 0ull;
        BOOL didPageon = NO;
        BOOL externalWrite = NO;
        (void)rdna4_ioaccel_res_sync_seed_ex(root, NO, &wsem, &wval, &didPageon, &externalWrite);
        if (externalWrite) {
            root->_writtenDirty = YES;
            gm_ioaccel_vram_note_tex_written(root);
        }
        if (didPageon) {
            atomic_store_explicit(&root->_hicHostDirty, true, memory_order_release);
            (void)gm_vk_note_hic_host_write(&RDNA4R.coreDev);
            anyDidPageon = YES;
        }
        if (wsem != VK_NULL_HANDLE && wval != 0ull) {
            [self rdna4AddExternalTimelineWait:wsem
                                         value:wval
                                         stage:VK_PIPELINE_STAGE_ALL_COMMANDS_BIT];
        }
    }
    if (anyDidPageon && RDNA4R.ok) {
        /* SDMA pageon ran after this segment's Vulkan CB was already recorded:
         * invalidate GFX12 GL2 before submitting so shaders never read stale lines. */
        (void)rdna4_oneshot(NULL, ^(VkCommandBuffer gcmd) {
            (void)gm_vk_cmd_emit_hic_gl2_barrier(&RDNA4R.coreDev, gcmd, false);
        }, NULL);
    }
}

- (void)rdna4ResyncIOAccelSharedTexturesAfterWait GM_OBJC_DIRECT {
    [self rdna4ResyncIOAccelSharedTexturesBeforeSubmit:YES];
}

/* Fence shared-VRAM write targets (including full-clear MTLLoadActionClear targets
 * skipped from _ioAccelReadTextures) against HUBP scanout retirement immediately before
 * vkQueueSubmit, strictly outside _q->_commitMu and queue_mu. */
- (void)rdna4FenceIOAccelWriteTargetsBeforeSubmit GM_OBJC_DIRECT {
    if (!_ioAccelWrittenTextures.count) return;
    for (RDNA4Texture *root in _ioAccelWrittenTextures) {
        if (!root || !root->_ioAccelSharedVram || !root->_ios) continue;
        VkSemaphore wsem = VK_NULL_HANDLE;
        uint64_t wval = 0ull;
        BOOL externalWrite = NO;
        (void)rdna4_ioaccel_res_sync_seed_flags(root, YES, YES, &wsem, &wval, NULL, &externalWrite);
        if (externalWrite) {
            root->_writtenDirty = YES;
            gm_ioaccel_vram_note_tex_written(root);
        }
        if (wsem != VK_NULL_HANDLE && wval != 0ull) {
            [self rdna4AddExternalTimelineWait:wsem
                                         value:wval
                                         stage:VK_PIPELINE_STAGE_ALL_COMMANDS_BIT];
        }
    }
}

- (void)rdna4RecordCommittedSharedSignals GM_OBJC_DIRECT {
    if (!_eventSegments.count) return;
    /* Do not advertise committed GPU signals for CBs with standin host_import or
     * non-ioaccel_vram IOSurface writes: those shared events must wait for CPU
     * staging publish in rdna4RetireCompleted, so advertising them here would
     * cause waiting consumers to stall in rdna4_event_prepare_gpu_wait. */
    if (gm_cb_has_non_ioaccel_ios_write(self)) return;
    NSMutableArray *recorded = nil;
    BOOL seenVkCmd = NO;
    for (RDNA4CommandSegment *seg in _eventSegments) {
        if (seg->hostOnly) {
            seenVkCmd = NO;
            continue;
        }
        if (seg->_vk != VK_NULL_HANDLE) seenVkCmd = YES;
        if (!seenVkCmd || seg->iosWritebacks.count > 0u || seg->signals.count > 4u) continue;
        for (NSArray *sig in seg->signals) {
            if (sig.count < 2 || !rdna4_event_is_shared(sig[0])) continue;
            uint64_t sv = [sig[1] unsignedLongLongValue];
            if (sv == 0ull) continue;
            if (rdna4_event_note_gpu_commit(sig[0], sv)) {
                if (!recorded) recorded = [NSMutableArray array];
                [recorded addObject:@[ sig[0], @(sv) ]];
            }
        }
    }
    if (recorded.count) {
        pthread_mutex_lock(&_retireMu);
        if (!_committedSharedSignals) _committedSharedSignals = recorded;
        else [_committedSharedSignals addObjectsFromArray:recorded];
        pthread_mutex_unlock(&_retireMu);
    }
}

- (void)rdna4MarkSharedSignalSubmitted:(id)ev value:(uint64_t)val GM_OBJC_DIRECT {
    if (!ev || val == 0ull || !rdna4_event_is_shared(ev)) return;
    BOOL matched = NO;
    pthread_mutex_lock(&_retireMu);
    for (NSUInteger idx = 0; idx < _committedSharedSignals.count; ++idx) {
        NSArray *entry = _committedSharedSignals[idx];
        if (entry.count >= 2 && entry[0] == ev && [entry[1] unsignedLongLongValue] == val) {
            [_committedSharedSignals removeObjectAtIndex:idx];
            matched = YES;
            break;
        }
    }
    pthread_mutex_unlock(&_retireMu);
    rdna4_event_note_gpu_submit(ev, val, matched);
}

- (void)rdna4CancelCommittedSharedSignalsForSegment:(RDNA4CommandSegment *)seg GM_OBJC_DIRECT {
    if (!seg || !seg->signals.count) return;
    NSMutableArray *cancelled = nil;
    pthread_mutex_lock(&_retireMu);
    if (_committedSharedSignals.count) {
        for (NSArray *sig in seg->signals) {
            if (sig.count < 2 || !rdna4_event_is_shared(sig[0])) continue;
            uint64_t sv = [sig[1] unsignedLongLongValue];
            for (NSUInteger idx = 0; idx < _committedSharedSignals.count; ++idx) {
                NSArray *entry = _committedSharedSignals[idx];
                if (entry.count >= 2 && entry[0] == sig[0] && [entry[1] unsignedLongLongValue] == sv) {
                    if (!cancelled) cancelled = [NSMutableArray array];
                    [cancelled addObject:entry[0]];
                    [_committedSharedSignals removeObjectAtIndex:idx];
                    break;
                }
            }
        }
    }
    pthread_mutex_unlock(&_retireMu);
    for (id ev in cancelled) {
        rdna4_event_cancel_gpu_commit(ev);
    }
}

- (void)rdna4CancelCommittedSharedSignal:(id)ev value:(uint64_t)val GM_OBJC_DIRECT {
    if (!ev || !rdna4_event_is_shared(ev)) return;
    BOOL matched = NO;
    pthread_mutex_lock(&_retireMu);
    for (NSUInteger idx = 0; idx < _committedSharedSignals.count; ++idx) {
        NSArray *entry = _committedSharedSignals[idx];
        if (entry.count >= 2 && entry[0] == ev && [entry[1] unsignedLongLongValue] == val) {
            [_committedSharedSignals removeObjectAtIndex:idx];
            matched = YES;
            break;
        }
    }
    pthread_mutex_unlock(&_retireMu);
    if (matched) rdna4_event_cancel_gpu_commit(ev);
}

- (void)rdna4ReleaseCommittedSharedSignals GM_OBJC_DIRECT {
    NSArray *rem = nil;
    pthread_mutex_lock(&_retireMu);
    if (_committedSharedSignals.count) {
        rem = [_committedSharedSignals copy];
        [_committedSharedSignals removeAllObjects];
    }
    pthread_mutex_unlock(&_retireMu);
    for (NSArray *entry in rem) {
        if (entry.count >= 1) rdna4_event_cancel_gpu_commit(entry[0]);
    }
}

- (BOOL)rdna4DrainExtWaitsCpu GM_OBJC_DIRECT {
    if (_core.ext_wait_count == 0u) return YES;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.wait_semaphores) {
        _core.ext_wait_count = 0u;
        return YES;
    }
    VkSemaphoreWaitInfo wi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = _core.ext_wait_count,
        .pSemaphores = _core.ext_wait_sems,
        .pValues = _core.ext_wait_vals,
    };
    const uint64_t waitNs = rdna4_is_ws() ? UINT64_C(5000000000) : UINT64_C(30000000000);
    VkResult wr = RDNA4R.coreDev.vk.wait_semaphores(RDNA4R.dev, &wi, waitNs);
    _core.ext_wait_count = 0u;
    if (wr == VK_ERROR_DEVICE_LOST) {
        rdna4_quarantine(self, wr);
        return NO;
    }
    return YES;
}

- (void)rdna4TouchLinearTexture:(RDNA4Texture *)tex skipIoAccelPageon:(BOOL)skipPageon forWrite:(BOOL)forWrite {
    if (!tex) return;
    RDNA4Texture *root = tex;
    while (root && root->_parentTex) root = root->_parentTex;
    if (!root) return;
    if (root->_parentBuf && root->_parentBuf->_hasManaged) {
        [self rdna4TouchManaged:root->_parentBuf];
    }
    if ([root rdna4LinearNeedsInit] && ![_linearInitTextures containsObject:root]) {
        [_linearInitTextures addObject:root];
    }
    if (root->_ioAccelSharedVram && root->_ios) {
        [self rdna4SyncIOAccelSharedTexture:root skipPageon:skipPageon forWrite:forWrite];
    }
}

- (void)rdna4TouchLinearTexture:(RDNA4Texture *)tex skipIoAccelPageon:(BOOL)skipPageon {
    [self rdna4TouchLinearTexture:tex skipIoAccelPageon:skipPageon forWrite:NO];
}

- (void)rdna4TouchLinearTexture:(RDNA4Texture *)tex {
    [self rdna4TouchLinearTexture:tex skipIoAccelPageon:NO forWrite:NO];
}

- (void)rdna4UseResource:(id)resource usage:(MTLResourceUsage)usage {
    if (!resource) return;
    [self rdna4Retain:resource];
    if ((usage & MTLResourceUsageWrite) != 0u) {
        gm_cb_track_res_sync(self, resource, YES);
    }
    if ([resource isKindOfClass:RDNA4Buffer.class]) {
        [self rdna4TouchManaged:(RDNA4Buffer *)resource];
    } else if ([resource isKindOfClass:RDNA4Texture.class]) {
        [self rdna4TouchLinearTexture:(RDNA4Texture *)resource
                    skipIoAccelPageon:NO
                             forWrite:((usage & MTLResourceUsageWrite) != 0u) ? YES : NO];
    } else if ([resource isKindOfClass:NSClassFromString(@"RDNA4IntersectionFunctionTable")] ||
               [resource isKindOfClass:NSClassFromString(@"RDNA4VisibleFunctionTable")]) {
        [self rdna4MarkIndirectArgbufOrRT];
    } else if ([resource respondsToSelector:@selector(rdna4CurrentPrimData)]) {
        id prim = [resource performSelector:@selector(rdna4CurrentPrimData)];
        if (prim) [self rdna4Retain:prim];
    }
}

- (void)useResidencySet:(id<MTLResidencySet>)residencySet {
    if (![residencySet isKindOfClass:RDNA4ResidencySet.class]) return;
    RDNA4ResidencySnapshot *snap = [(RDNA4ResidencySet *)residencySet rdna4Snapshot];
    if (snap) {
        [self rdna4AttachResidencySnapshot:snap];
    }
}

- (void)useResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self useResidencySet:residencySets[i]];
}

- (RDNA4Buffer *)rdna4BindStageRTPrimTable:(RDNA4ResourceBindings *)p rtSlots:(const RDNA4RTStageSlots *)rtSlots GM_OBJC_DIRECT {
    if (!p || !p->rtPrimDataTable) return nil;
    rdna4rt_stage_prim_table_t tbl;
    memset(&tbl, 0, sizeof(tbl));
    if (!rdna4_rt_fill_stage_prim_table(self, _dev, rtSlots, &tbl)) return nil;
    RDNA4Buffer *buf = nil;
    NSUInteger off = 0;
    if (![self rdna4Bytes:&tbl length:sizeof(tbl) buffer:&buf offset:&off]) return nil;
    return buf;
}

- (void)rdna4BindStageRTPrimTable:(RDNA4ResourceBindings *)p GM_OBJC_DIRECT {
    (void)[self rdna4BindStageRTPrimTable:p rtSlots:NULL];
}

static void gm_cf_release_bytes_chunk_tag(void *tag) {
    if (tag) CFRelease((CFTypeRef)tag);
}

- (BOOL)rdna4Bytes:(const void *)bytes length:(NSUInteger)len buffer:(RDNA4Buffer * __strong *)bufOut offset:(NSUInteger *)offOut {
    if (bufOut) *bufOut = nil;
    if (offOut) *offOut = 0;
    if (!bytes || !len || !_dev) return NO;

    /* Fast path: sub-allocate 256-byte-aligned slice from per-CB staging ring (<= 4096 B). */
    if (len <= GM_BYTES_RING_INLINE_MAX && _bytesRing.pool) {
        uint64_t doneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
        gm_bytes_slice_t slice;
        if (gm_bytes_ring_alloc(&_bytesRing, bytes, (uint64_t)len, doneSer, &slice) && slice.chunk) {
            if (!slice.chunk->user_tag) {
                RDNA4Buffer *wrap = [[RDNA4Buffer alloc] initWithDevice:_dev bytesRingChunk:slice.chunk];
                if (wrap) {
                    slice.chunk->user_tag = (void *)CFBridgingRetain(wrap);
                    slice.chunk->tag_dtor = gm_cf_release_bytes_chunk_tag;
                }
            }
            if (slice.chunk->user_tag) {
                if (bufOut) *bufOut = (__bridge RDNA4Buffer *)slice.chunk->user_tag;
                if (offOut) *offOut = (NSUInteger)slice.offset;
                return YES;
            }
        }
    }

    /* Fail-closed fallback for payloads > 4096 B or ring pool unavailability. */
    RDNA4Buffer *b = [[RDNA4Buffer alloc] initWithDevice:_dev length:len
                                                 options:MTLResourceStorageModeShared | RDNA4_OPT_HOST_CACHED
                                                   bytes:bytes noCopy:NO readOnly:NO heap:nil];
    if (!b) return NO;
    [self rdna4Retain:b];
    if (bufOut) *bufOut = b;
    return YES;
}

- (void)rdna4TouchManaged:(RDNA4Buffer *)buf {
    if (buf && buf->_hasManaged) gm_cb_touch_managed(&_core, &buf->_managed);
}

- (void)rdna4MarkGlobalManagedDrain {
    gm_cb_mark_global_managed_drain(&_core);
}

- (void)rdna4MarkIndirectArgbufOrRT {
    gm_cb_mark_indirect_argbuf_or_rt(&_core);
}

/* O(1) check across attached residency snapshots: returns NO with ZERO heap alloc
 * and ZERO buffer scan when every attached residency set holds only RDNA4Buffers! */
- (BOOL)rdna4ResidencyNeedsPerDispatchScan {
    for (RDNA4ResidencySnapshot *snap in _residencySnaps) {
        if ([snap rdna4NeedsPerDispatchScan]) return YES;
    }
    return NO;
}

- (void)rdna4EnumerateResidencyTextures:(void (^)(RDNA4Texture *tex, BOOL *stop))block {
    if (!block || !_residencySnaps.count) return;
    BOOL stop = NO;
    for (RDNA4ResidencySnapshot *snap in _residencySnaps) {
        if (snap->_nonAsyncTextures.count) {
            for (RDNA4Texture *tex in snap->_nonAsyncTextures) {
                block(tex, &stop);
                if (stop) return;
            }
        }
        if (snap->_heaps.count) {
            for (RDNA4Heap *h in snap->_heaps) {
                if (![h rdna4HasLiveTextures]) continue;
                NSArray *liveTex = [h rdna4LiveTextures];
                for (RDNA4Texture *tex in liveTex) {
                    block(tex, &stop);
                    if (stop) return;
                }
            }
        }
    }
}

- (void)rdna4AddExternalTimelineWait:(VkSemaphore)sem value:(uint64_t)val stage:(VkPipelineStageFlags)stage {
    if (sem == VK_NULL_HANDLE || val == 0ull) return;
    if (RDNA4R.ok && RDNA4R.coreDev.vk.get_semaphore_counter_value) {
        uint64_t curVal = 0ull;
        if (RDNA4R.coreDev.vk.get_semaphore_counter_value(RDNA4R.dev, sem, &curVal) == VK_SUCCESS &&
            curVal >= val) {
            return;
        }
    }
    if (gm_cb_add_ext_timeline_wait(&_core, sem, val, stage)) return;
    /* Overflow past GM_CB_MAX_EXT_WAITS (5): fail closed with synchronous wait. */
    if (RDNA4R.ok && RDNA4R.coreDev.vk.wait_semaphores) {
        VkSemaphoreWaitInfo wi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1u,
            .pSemaphores = &sem,
            .pValues = &val,
        };
        const uint64_t waitNs = rdna4_is_ws() ? UINT64_C(5000000000) : UINT64_C(30000000000);
        VkResult wr = RDNA4R.coreDev.vk.wait_semaphores(RDNA4R.dev, &wi, waitNs);
        if (wr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(self, wr);
    }
}

/* Returns all declared residency resources (buffers, textures, heaps, acceleration
 * structures, VFTs, and IFTs) for argument-table and indirect resource preparation;
 * hot compute dispatch gates via O(1) rdna4ResidencyNeedsPerDispatchScan first. */
- (NSSet *)rdna4ResidencyDeclaredResources {
    if (!_residencySnaps.count) return nil;
    NSMutableSet *out = [NSMutableSet set];
    for (RDNA4ResidencySnapshot *snap in _residencySnaps) {
        if (snap->_retainedAllocs.count) [out addObjectsFromArray:snap->_retainedAllocs];
        if (snap->_nonAsyncTextures.count) [out addObjectsFromArray:snap->_nonAsyncTextures];
        if (snap->_heaps.count) [out addObjectsFromArray:snap->_heaps];
    }
    return out.count ? out : nil;
}

- (void)rdna4HoldIOSurfaceUseCount:(RDNA4Texture *)t GM_OBJC_DIRECT {
    if (!t || !gm_cb_uc_inflight_enabled()) return;
    IOSurfaceRef surf = [t rdna4UCSurface];
    if (!surf) return;
    if (!_ucSurfaces) _ucSurfaces = [NSMutableArray array];
    id obj = (__bridge id)surf;
    if ([_ucSurfaces indexOfObjectIdenticalTo:obj] == NSNotFound) {
        IOSurfaceIncrementUseCount(surf);
        [_ucSurfaces addObject:obj];
    }
}

- (void)rdna4ReleaseIOSurfaceUseCounts GM_OBJC_DIRECT {
    if (!_ucSurfaces.count) return;
    for (id obj in _ucSurfaces) {
        IOSurfaceRef surf = (__bridge IOSurfaceRef)obj;
        if (surf) IOSurfaceDecrementUseCount(surf);
    }
    [_ucSurfaces removeAllObjects];
}

- (void)rdna4AddInternalCompletedHandler:(void (^)(void))block {
    if (!block) return;
    if (!_internalCompletedHandlers) _internalCompletedHandlers = [NSMutableArray array];
    [_internalCompletedHandlers addObject:[block copy]];
}

- (void)rdna4IOWritten:(RDNA4Texture *)t skipIoAccelPageon:(BOOL)skipPageon {
    if (!t) return;
    /* Walk _parentTex directly: rootResource returns RDNA4Buffer for buffer-backed views. */
    while (t->_parentTex) t = t->_parentTex;
    [self rdna4TouchLinearTexture:t skipIoAccelPageon:skipPageon forWrite:YES];
    const BOOL parentRo = t->_hostReadOnly || (t->_parentBuf && t->_parentBuf->_hostReadOnly);
    if (t->_parentBuf &&
        gm_tex_parent_buf_write_action(true,
                                       [t rdna4BufLinear] ? true : false,
                                       [t rdna4IsTexel] ? true : false,
                                       parentRo ? true : false) == GM_BUF_TEX_WRITE_DIRECT_BUF) {
        [t->_parentBuf rdna4NotePreEncodeWrite:YES optimalTex:NO];
        [self rdna4TouchManaged:t->_parentBuf];
    }
    RDNA4Texture *root = t;
    [self rdna4Retain:root];
    if (root && root->_ios && root->_iosId != 0u && !root->_ioAccelSharedVram &&
        !root->_vsOwned && !root->_iosLinear) {
        [self rdna4NoteIOSPlaneWriter:root];
    }
    gm_cb_track_res_sync(self, root, YES);
    const BOOL isSharedVram = (root && root->_ioAccelSharedVram) ? YES : NO;
    if ([t rdna4IsIOS]) {
        [self rdna4HoldIOSurfaceUseCount:t];
        if (isSharedVram) {
            if (!_ioAccelWrittenTextures) _ioAccelWrittenTextures = [NSMutableArray array];
            if ([_ioAccelWrittenTextures indexOfObjectIdenticalTo:root] == NSNotFound) {
                [_ioAccelWrittenTextures addObject:root];
            }
            const bool hasGpuTl = (_q != nil) &&
                ((_core.uses_compute_queue ? _q->_sched.compute_tl_khandle : _q->_sched.gfx_tl_khandle) != 0u);
            if (gm_cb_iosurface_write_needs_staging_sync(false, true, hasGpuTl)) {
                _scheduleAfterPublish = YES;
                _hasNonVsIOSWrite = YES;
            }
        } else {
            _scheduleAfterPublish = YES;
            if (!root || !root->_vsOwned) _hasNonVsIOSWrite = YES;
            gm_cb_note_iosurface_write(&_core, [t rdna4IOSLinear] ? true : false);
        }
    }
    if (![_iow containsObject:t]) [_iow addObject:t];
    if (!isSharedVram &&
        (!t->_vsOwned || (t->_iosStaging && t->_iosStaging->_ptr)) &&
        ![_eventDirty containsObject:t]) {
        [_eventFlushed removeObject:t];
        [_eventDirty addObject:t];
    }
}

- (void)rdna4IOWritten:(RDNA4Texture *)t {
    [self rdna4IOWritten:t skipIoAccelPageon:NO];
}

- (BOOL)rdna4RecordWriteback:(RDNA4Texture *)t command:(VkCommandBuffer)cmd forceSync:(BOOL)forceSync GM_OBJC_DIRECT {
    RDNA4Texture *root = t;
    while (root->_parentTex) root = root->_parentTex;
    if (root->_ioAccelSharedVram) {
        return YES;
    }
    if (!root->_ios || root->_iosLinear || root->_vsOwned) {
        return rdna4_ios_writeback_for_queue(cmd, t, forceSync, _core.uses_compute_queue);
    }
    if (t->_hostReadOnly || root->_hostReadOnly) return NO;
    RDNA4Buffer *staging = (root->_iosStaging && root->_iosStaging->_isImported)
        ? root->_iosStaging : rdna4_ios_new_writeback(root);
    if (!staging || !rdna4_ios_record_writeback(cmd, root, staging, _core.uses_compute_queue)) return NO;
    if (staging == root->_iosStaging) [self rdna4RetainEncoded:staging];
    _hasIOSWritebacks = YES;
    GarnetIOSWriteback *wb = [GarnetIOSWriteback new];
    wb->buffer = staging;
    wb->gen = 0ull;

    if (_curSegment) {
        if (!_curSegment->iosWritebacks) _curSegment->iosWritebacks = [NSMapTable strongToStrongObjectsMapTable];
        [_curSegment->iosWritebacks setObject:wb forKey:root];
    } else {
        if (!_iosWritebacks) _iosWritebacks = [NSMapTable strongToStrongObjectsMapTable];
        [_iosWritebacks setObject:wb forKey:root];
    }
    return YES;
}

- (void)rdna4StampCommittedWritebackGens GM_OBJC_DIRECT {
    if (_eventSegments.count > 0u) {
        for (RDNA4CommandSegment *seg in _eventSegments) {
            if (!seg || !seg->iosWritebacks.count) continue;
            for (RDNA4Texture *root in seg->iosWritebacks.keyEnumerator) {
                GarnetIOSWriteback *wb = [seg->iosWritebacks objectForKey:root];
                if (wb && wb->gen == 0ull) {
                    wb->gen = atomic_fetch_add_explicit(&root->_iosWritebackLatestGen, 1ull,
                                                        memory_order_acq_rel) + 1ull;
                }
            }
        }
    }
    if (_iosWritebacks && _iosWritebacks.count > 0u) {
        for (RDNA4Texture *root in _iosWritebacks.keyEnumerator) {
            GarnetIOSWriteback *wb = [_iosWritebacks objectForKey:root];
            if (wb && wb->gen == 0ull) {
                wb->gen = atomic_fetch_add_explicit(&root->_iosWritebackLatestGen, 1ull,
                                                    memory_order_acq_rel) + 1ull;
            }
        }
    }
}

- (void)rdna4FlushEventWrites:(VkCommandBuffer)cmd {
    if (!_eventDirty.count) return;
    [self rdna4FlushPendingBarrierForAll];
    [self rdna4NotePendingBarrier:GARNET_SEG_DIRTY_FULL];
    NSArray<RDNA4Texture *> *dirty = [_eventDirty copy];
    [_eventDirty removeAllObjects];
    for (RDNA4Texture *t in dirty) {
        if (![self rdna4RecordWriteback:t command:cmd forceSync:YES]) {
            [self rdna4Fail:rdna4_err(51, @"texture writeback recording failed")];
            return;
        }
        if (cmd != VK_NULL_HANDLE) [_eventFlushed addObject:t];
    }
    if (cmd != VK_NULL_HANDLE) {
        rdna4_host_visibility_barrier(cmd);
    }
}

- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (block) [_scheduledHandlers addObject:[block copy]];
}

- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (block) [_completedHandlers addObject:[block copy]];
}

- (void)presentDrawable:(id<MTLDrawable>)drawable {
    if (!rdna4_is_ws()) gm_cb_frame_pacing_ensure_init();
    if (drawable) [_presentDrawables addObject:@[ drawable, @(0), @(0.0) ]];
    if (atomic_load_explicit(&_heldOnQueue, memory_order_acquire) && _q) {
        [_q rdna4FlushHeldCommandBuffers];
    }
}

- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime {
    if (!rdna4_is_ws()) gm_cb_frame_pacing_ensure_init();
    if (drawable) [_presentDrawables addObject:@[ drawable, @(1), @(presentationTime) ]];
    if (atomic_load_explicit(&_heldOnQueue, memory_order_acquire) && _q) {
        [_q rdna4FlushHeldCommandBuffers];
    }
}

- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
    if (!rdna4_is_ws()) gm_cb_frame_pacing_ensure_init();
    if (drawable) [_presentDrawables addObject:@[ drawable, @(2), @(duration) ]];
    if (atomic_load_explicit(&_heldOnQueue, memory_order_acquire) && _q) {
        [_q rdna4FlushHeldCommandBuffers];
    }
}

- (RDNA4CommandSegment *)rdna4EnsureEventSegment GM_OBJC_DIRECT {
    if (!_eventSegments) {
        _eventSegments = [NSMutableArray array];
    }
    if (!_curSegment) {
        _curSegment = [RDNA4CommandSegment new];
        [_eventSegments addObject:_curSegment];
    }
    return _curSegment;
}

- (BOOL)rdna4SealCurrentEventSegment GM_OBJC_DIRECT {
    if (!_curSegment) return YES;
    if (_recording && _vk != VK_NULL_HANDLE) {
        if (_eventDirty.count) {
            [self rdna4FlushEventWrites:_vk];
            if (_encErr) return NO;
        }
        if (RDNA4R.ok && RDNA4R.coreDev.vk.end_command_buffer) {
            VkResult er = RDNA4R.coreDev.vk.end_command_buffer(_vk);
            if (er != VK_SUCCESS) {
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer(event split) failed: %d", er])];
                return NO;
            }
        }
        _curSegment->_vk = _vk;
        _curSegment->_pool = _pool;
        _curSegment->_isCompute = (_q && _q->_compPool != VK_NULL_HANDLE && _pool == _q->_compPool) ? YES : NO;
        _curSegment->ended = YES;
        _vk = VK_NULL_HANDLE;
        _pool = VK_NULL_HANDLE;
        _core.vk_cmd = VK_NULL_HANDLE;
        _recording = NO;
        _ended = NO;
        _dbRingsBound = NO;
    } else {
        _curSegment->ended = YES;
    }
    if (_fenceUpdates.count > _fenceUpdatesSealedCount) {
        for (NSUInteger fi = _fenceUpdatesSealedCount; fi < _fenceUpdates.count; ++fi) {
            [_curSegment->fenceUpdates addObject:_fenceUpdates[fi]];
        }
        _fenceUpdatesSealedCount = _fenceUpdates.count;
    }
    if (_fenceWaits.count > _fenceWaitsSealedCount) {
        for (NSUInteger fi = _fenceWaitsSealedCount; fi < _fenceWaits.count; ++fi) {
            [_curSegment->fenceWaits addObject:_fenceWaits[fi]];
        }
        _fenceWaitsSealedCount = _fenceWaits.count;
    }
    return YES;
}

/* Ordered mid-CB event segmentation: split RDNA4CommandSegments around encodeSignalEvent: /
 * encodeWaitForEvent: so intra-CB signal+wait and cross-queue waits never self-deadlock. */
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    if (_committed || atomic_load_explicit(&_heldOnQueue, memory_order_acquire) || _ended) {
        [self rdna4Fail:@"encodeSignalEvent after the command buffer was finished"];
        return;
    }
    if (!rdna4_event_is_shared(event) && ![event conformsToProtocol:@protocol(MTLEvent)]) {
        [self rdna4Fail:@"encodeSignalEvent: the object is not a Metal event"];
        return;
    }
    [self rdna4Retain:event];
    RDNA4CommandSegment *seg = [self rdna4EnsureEventSegment];
    [seg->signals addObject:@[ event, @(value) ]];
    _pendingIndirectBarrierMask = 0u;
    gm_hazard_on_barrier(&_hazard, true);
    if (![self rdna4SealCurrentEventSegment]) return;
    _curSegment = [RDNA4CommandSegment new];
    [_eventSegments addObject:_curSegment];
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    unsigned int defaultMs = RDNA4R.timelineSync.capable ? 60000u : 5000u;
    [self encodeWaitForEvent:event value:value timeout:defaultMs];
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(unsigned int)timeoutMs {
    if (!event) return;
    if (_committed || atomic_load_explicit(&_heldOnQueue, memory_order_acquire) || _ended) {
        [self rdna4Fail:@"encodeWaitForEvent after the command buffer was finished"];
        return;
    }
    if (!rdna4_event_is_shared(event) && ![event conformsToProtocol:@protocol(MTLEvent)]) {
        [self rdna4Fail:@"encodeWaitForEvent: the object is not a Metal event"];
        return;
    }
    [self rdna4Retain:event];
    RDNA4CommandSegment *seg = [self rdna4EnsureEventSegment];
    BOOL hasPrior = (_recording && _vk != VK_NULL_HANDLE) || seg->signals.count > 0;
    if (hasPrior) {
        if (![self rdna4SealCurrentEventSegment]) return;
        _curSegment = [RDNA4CommandSegment new];
        [_eventSegments addObject:_curSegment];
        seg = _curSegment;
    }
    uint64_t timeoutNs = (timeoutMs > 0u) ? ((uint64_t)timeoutMs * UINT64_C(1000000)) : UINT64_C(5000000000);
    [seg->waits addObject:@[ event, @(value), @(timeoutNs) ]];
    _pendingIndirectBarrierMask = 0u;
    gm_hazard_on_barrier(&_hazard, true);
    if (rdna4_event_is_shared(event)) _followsSharedWait = YES;
}

/* The queue lock protects the pending tail and the registration of its first waiter. */
static dispatch_group_t gm_cb_submission_group_locked(RDNA4CommandBuffer *cb) {
    if (!cb->_deferredSubmission) {
        cb->_deferredSubmission = dispatch_group_create();
        dispatch_group_enter(cb->_deferredSubmission);
    }
    return cb->_deferredSubmission;
}

static BOOL gm_cb_enqueue_order_enabled(void) {
    static BOOL enabled = YES;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *v = getenv("GARNET_ENQUEUE_ORDER");
        enabled = !rdna4_is_ws() && !(v && v[0] == '0' && v[1] == '\0');
    });
    return enabled;
}

/* The caller holds _commitMu. A group that is already empty puts nothing in the way. */
static dispatch_group_t gm_cb_still_pending(dispatch_group_t group) {
    return (group && dispatch_group_wait(group, DISPATCH_TIME_NOW) != 0) ? group : nil;
}

static dispatch_group_t gm_cb_queue_tail_locked(RDNA4CommandQueue *queue) {
    if (queue->_enqueueTailGate) return gm_cb_still_pending(queue->_enqueueTailGate);
    RDNA4CommandBuffer *tail = queue->_lastOrderedCommit;
    return tail ? (tail->_submissionOrder ?: gm_cb_submission_group_locked(tail)) : nil;
}

/* The caller holds _commitMu. Lets the buffers behind an enqueued one go. */
static void gm_cb_open_enqueue_gate_locked(RDNA4CommandBuffer *cb) {
    dispatch_group_t gate = cb->_enqueueGate;
    if (!gate) return;
    cb->_enqueueGate = nil;
    if (cb->_q->_enqueueTailGate == gate) cb->_q->_enqueueTailGate = nil;
    dispatch_group_leave(gate);
}

/* Reserves this buffer's place in the queue. Buffers enqueued or committed later wait for it, even
 * when another thread commits them first. */
- (void)enqueue {
    gm_cb_status_t expected = GM_CB_STATUS_NOT_ENQUEUED;
    if (!atomic_compare_exchange_strong_explicit(
            &_core.status, &expected, GM_CB_STATUS_ENQUEUED,
            memory_order_acq_rel, memory_order_acquire)) return;
    if (!_q || !gm_cb_enqueue_order_enabled()) return;
    pthread_mutex_lock(&_q->_commitMu);
    _enqueuePrior = gm_cb_queue_tail_locked(_q);
    _enqueueGate = dispatch_group_create();
    dispatch_group_enter(_enqueueGate);
    _enqueueReserved = YES;
    _q->_enqueueTailGate = _enqueueGate;
    _q->_lastOrderedCommit = nil;
    pthread_mutex_unlock(&_q->_commitMu);
}

// The caller holds _commitMu so a direct wait cannot retire frames out of submission order.
- (void)rdna4ChainIOSurfaceHandoff GM_OBJC_DIRECT {
    const gm_cb_iosurface_handoff_plan_t plan = gm_cb_plan_iosurface_handoff(
        _hasIOSWritebacks ? true : false,
        _presentDrawables.count,
        _q->_lastIOSurfaceHandoff != nil);
    if (!plan.require_async_retire) return;
    if (!_retireDoneSem) _retireDoneSem = dispatch_semaphore_create(0);
    _asyncCommitted = YES;
    if (plan.wait_prior_handoff) _priorIOSurfaceHandoff = _q->_lastIOSurfaceHandoff;
    if (plan.publish_new_handoff) {
        _iosHandoff = dispatch_group_create();
        dispatch_group_enter(_iosHandoff);
        _q->_lastIOSurfaceHandoff = _iosHandoff;
    }
}

- (BOOL)rdna4WaitTimelineVal:(uint64_t)sigVal onComputeQueue:(BOOL)isCompute GM_OBJC_DIRECT {
    if (!_q || !RDNA4R.ok || gm_vk_is_quarantined(&RDNA4R.coreDev)) return NO;
    /* Check global GPU hang flag on the RO WB seqno page without a syscall.
     * Do not compare gm_seqno_page_is_retired() against sigVal or _pser: RDNA4R.seqnoPage
     * tracks kernel ring seqnos for g_grntConn, whereas sigVal is a per-queue Vulkan timeline
     * counter submitted on RADV's separate kernel session. */
    if (RDNA4R.seqnoPage.attached) {
        bool hung = false, poisoned = false;
        if (gm_seqno_page_is_faulted(&RDNA4R.seqnoPage, &hung, &poisoned) && hung) {
            rdna4_quarantine(self, VK_ERROR_DEVICE_LOST);
            return NO;
        }
    }
    VkSemaphore sem = isCompute ? _q->_sched.compute_timeline : _q->_sched.gfx_timeline;
    if (sigVal && sem != VK_NULL_HANDLE && RDNA4R.coreDev.vk.wait_semaphores) {
        if (RDNA4R.coreDev.vk.get_semaphore_counter_value) {
            uint64_t curVal = 0ull;
            VkResult cr = RDNA4R.coreDev.vk.get_semaphore_counter_value(RDNA4R.dev, sem, &curVal);
            if (cr == VK_SUCCESS && curVal >= sigVal) return YES;
            if (cr == VK_ERROR_DEVICE_LOST) {
                rdna4_quarantine(self, cr);
                return NO;
            }
        }
        VkSemaphoreWaitInfo wi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1u,
            .pSemaphores = &sem,
            .pValues = &sigVal,
        };
        /* Bound timeline waits so WindowServer never stalls until userspace watchdog kill. */
        const uint64_t waitNs = rdna4_is_ws() ? UINT64_C(5000000000) : UINT64_C(30000000000);
        VkResult wr = RDNA4R.coreDev.vk.wait_semaphores(RDNA4R.dev, &wi, waitNs);
        if (wr == VK_ERROR_DEVICE_LOST) {
            rdna4_quarantine(self, wr);
        } else if (wr == VK_TIMEOUT) {
            RDNA4LOG("rdna4WaitTimelineVal timeout sig=%llu compute=%d ws=%d",
                     (unsigned long long)sigVal, isCompute ? 1 : 0, rdna4_is_ws() ? 1 : 0);
            if (RDNA4R.seqnoPage.attached) {
                bool hung = false, poisoned = false;
                if (gm_seqno_page_is_faulted(&RDNA4R.seqnoPage, &hung, &poisoned) && hung) {
                    rdna4_quarantine(self, VK_ERROR_DEVICE_LOST);
                }
            }
        }
        return wr == VK_SUCCESS;
    } else {
        VkQueue dq = (isCompute && RDNA4R.coreDev.compute_q != VK_NULL_HANDLE)
            ? RDNA4R.coreDev.compute_q : RDNA4R.q;
        const int qKind = (isCompute && dq == RDNA4R.coreDev.compute_q) ? 1 : 0;
        const uint64_t waitNs = gm_azero_drain_budget_ns(rdna4_is_ws() ? true : false);
        return rdna4_drain_queue_bounded(dq, qKind, waitNs) == VK_SUCCESS;
    }
    return NO;
}

- (BOOL)rdna4AwaitEventList:(NSArray *)waits GM_OBJC_DIRECT {
    for (NSArray *wait in waits) {
        if (wait.count < 2) continue;
        id ev = wait[0];
        uint64_t target = [wait[1] unsignedLongLongValue];
        uint64_t timeoutNs = (wait.count >= 3) ? [wait[2] unsignedLongLongValue] : UINT64_C(5000000000);

        if (!rdna4_event_is_shared(ev)) {
            int prc = rdna4_event_wait_plain(ev, target, timeoutNs);
            if (prc > 0) continue;
            if (prc < 0) {
                [self rdna4Fail:rdna4_err(58, @"awaited event producer failed")];
            } else {
                RDNA4LOG_WARN("RDNA4CommandBuffer %p: timed out waiting for event >= %llu",
                              (__bridge void *)self, (unsigned long long)target);
                [self rdna4Fail:rdna4_err(57, @"timed out waiting for event")];
            }
            return NO;
        }

        /* ABI 2.0 fast path: kernel timeline syncobj + IRQ async Mach wake (zero polling). */
        gm_timeline_wait_rc_t trc = rdna4_event_await_timeline(ev, target, timeoutNs);
        if (trc == GM_TL_WAIT_SATISFIED) continue;
        if (trc == GM_TL_WAIT_POISONED) {
            [self rdna4Fail:rdna4_err(71, @"awaited shared event timeline poisoned")];
            return NO;
        }
        if (trc == GM_TL_WAIT_TIMEOUT) {
            RDNA4LOG_WARN("RDNA4CommandBuffer %p: kernel timeline timed out waiting for shared event >= %llu",
                          (__bridge void *)self, (unsigned long long)target);
            [self rdna4Fail:rdna4_err(71, @"timed out waiting for shared event")];
            return NO;
        }

        /* Fail-closed fallback when kernel timeline syncobj is unavailable. */
        uint64_t startNs = rdna4_now();
        for (;;) {
            if (rdna4_event_value(ev) >= target) break;
            if (rdna4_event_failed(ev, target)) {
                [self rdna4Fail:rdna4_err(71, @"awaited shared event failed")];
                return NO;
            }
            if (gm_vk_is_quarantined(&RDNA4R.coreDev)) {
                [self rdna4Fail:rdna4_err(71, @"device quarantined while waiting for shared event")];
                return NO;
            }
            if ((rdna4_now() - startNs) >= timeoutNs) {
                RDNA4LOG_WARN("RDNA4CommandBuffer %p: timed out waiting for shared event >= %llu",
                              (__bridge void *)self, (unsigned long long)target);
                [self rdna4Fail:rdna4_err(71, @"timed out waiting for shared event")];
                return NO;
            }
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 250000L };
            nanosleep(&ts, NULL);
        }
    }
    return YES;
}

- (void)rdna4FailAllEventSegmentSignalsFrom:(NSUInteger)startIdx GM_OBJC_DIRECT {
    NSMutableArray *rem = [NSMutableArray array];
    for (NSUInteger i = startIdx; i < _eventSegments.count; ++i) {
        RDNA4CommandSegment *seg = _eventSegments[i];
        if (seg->signals.count) [rem addObjectsFromArray:seg->signals];
    }
    if (rem.count) rdna4_event_fail_signals(rem);
}

- (BOOL)rdna4SubmitAndWaitSingleCmd:(VkCommandBuffer)cmd isCompute:(BOOL)isCompute GM_OBJC_DIRECT {
    if (_encErr) return NO;
    if (cmd == VK_NULL_HANDLE || !RDNA4R.ok) return YES;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->queue_submit || !vk->wait_for_fences) return NO;
    VkFence fence = VK_NULL_HANDLE;
    if (rdna4_fence_take(&fence) != VK_SUCCESS || fence == VK_NULL_HANDLE)
        return NO;

    const BOOL useComp = (isCompute && RDNA4R.asyncComputeOn && RDNA4R.coreDev.compute_q != VK_NULL_HANDLE);

    VkSemaphore azSem = VK_NULL_HANDLE;
    uint64_t azVal = 0ull;
    if (useComp) {
        BOOL needCpuDrain = NO;
        if (!rdna4_mem_zero_get_gpu_wait(&azSem, &azVal, NULL, &needCpuDrain) && needCpuDrain) {
            rdna4_mem_zero_drain();
        }
    }

    (void)gm_bytes_ring_flush_bar0_if_dirty(&_bytesRing);

    /* Hold _commitMu + queue lock BEFORE sampling cross-queue waits and incrementing
     * *_signal_seq so Vulkan timeline signal values are strictly monotonic in submit order. */
    if (_q) pthread_mutex_lock(&_q->_commitMu);
    if (useComp) rdna4_compute_qlock();
    else rdna4_qlock();

    VkSemaphore waitSems[8];
    uint64_t waitVals[8];
    VkPipelineStageFlags waitStages[8];
    uint32_t nw = 0u;
    VkSemaphore sigSem = VK_NULL_HANDLE;
    uint64_t sigVal = 0ull;
    if (_q) {
        uint64_t gfxSeq = atomic_load_explicit(&_q->_sched.gfx_signal_seq, memory_order_acquire);
        uint64_t compSeq = atomic_load_explicit(&_q->_sched.compute_signal_seq, memory_order_acquire);
        VkSemaphore crossSem = VK_NULL_HANDLE;
        uint64_t crossVal = 0ull;
        if (gm_cmd_sched_select_cross_ring_wait(
                useComp ? true : false,
                gfxSeq, _q->_sched.gfx_timeline,
                compSeq, _q->_sched.compute_timeline,
                &crossSem, &crossVal)) {
            waitSems[nw] = crossSem;
            waitVals[nw] = crossVal;
            waitStages[nw] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            nw++;
        }
        if (useComp && azSem != VK_NULL_HANDLE && azVal != 0ull && nw < 8u) {
            waitSems[nw] = azSem;
            waitVals[nw] = azVal;
            waitStages[nw] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT |
                             VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
            nw++;
        }
        for (uint32_t ei = 0u; ei < _core.ext_wait_count && nw < 8u; ++ei) {
            VkSemaphore es = _core.ext_wait_sems[ei];
            uint64_t ev = _core.ext_wait_vals[ei];
            if (es == VK_NULL_HANDLE || ev == 0ull) continue;
            BOOL dup = NO;
            for (uint32_t j = 0u; j < nw; ++j) {
                if (waitSems[j] == es) {
                    if (ev > waitVals[j]) waitVals[j] = ev;
                    dup = YES;
                    break;
                }
            }
            if (dup) continue;
            VkPipelineStageFlags st = _core.ext_wait_stages[ei]
                ? _core.ext_wait_stages[ei] : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            if (useComp) {
                st &= ~(VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
                        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                        VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT);
                if (st == 0u) st = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
            }
            waitSems[nw] = es;
            waitVals[nw] = ev;
            waitStages[nw] = st;
            nw++;
        }
        if (useComp && _q->_sched.compute_timeline != VK_NULL_HANDLE) {
            sigSem = _q->_sched.compute_timeline;
            sigVal = atomic_fetch_add_explicit(&_q->_sched.compute_signal_seq, 1ull, memory_order_acq_rel) + 1ull;
        } else if (!useComp && _q->_sched.gfx_timeline != VK_NULL_HANDLE) {
            sigSem = _q->_sched.gfx_timeline;
            sigVal = atomic_fetch_add_explicit(&_q->_sched.gfx_signal_seq, 1ull, memory_order_acq_rel) + 1ull;
        }
    }

    VkTimelineSemaphoreSubmitInfo tsi = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = nw,
        .pWaitSemaphoreValues = nw ? waitVals : NULL,
        .signalSemaphoreValueCount = (sigSem != VK_NULL_HANDLE) ? 1u : 0u,
        .pSignalSemaphoreValues = (sigSem != VK_NULL_HANDLE) ? &sigVal : NULL,
    };
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = (nw || sigSem != VK_NULL_HANDLE) ? &tsi : NULL,
        .waitSemaphoreCount = nw,
        .pWaitSemaphores = nw ? waitSems : NULL,
        .pWaitDstStageMask = nw ? waitStages : NULL,
        .commandBufferCount = 1u,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = (sigSem != VK_NULL_HANDLE) ? 1u : 0u,
        .pSignalSemaphores = (sigSem != VK_NULL_HANDLE) ? &sigSem : NULL,
    };

    if (RDNA4R.coreDev.bar.full_bar || RDNA4R.coreDev.bar.shared_vram_mode != GM_SHARED_VRAM_FORCE_OFF) gm_wc_sfence();
    VkResult sr = vk->queue_submit(useComp ? RDNA4R.coreDev.compute_q : RDNA4R.q, 1u, &si, fence);
    if ((sr == VK_ERROR_OUT_OF_HOST_MEMORY || sr == VK_ERROR_OUT_OF_DEVICE_MEMORY) && sigSem != VK_NULL_HANDLE) {
        atomic_fetch_sub_explicit(useComp ? &_q->_sched.compute_signal_seq : &_q->_sched.gfx_signal_seq,
                                  1ull, memory_order_acq_rel);
    }
    if (useComp) rdna4_compute_qunlock();
    else rdna4_qunlock();
    if (_q) {
        if (sr == VK_SUCCESS && sigSem != VK_NULL_HANDLE) {
            [_q rdna4NoteQueueSubmittedCompute:useComp];
        }
        pthread_mutex_unlock(&_q->_commitMu);
    }
    if (sr != VK_SUCCESS) {
        rdna4_fence_give(fence);
        if (sr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(self, sr);
        return NO;
    }
    _core.ext_wait_count = 0u;
    const uint64_t waitNs = gm_azero_drain_budget_ns(rdna4_is_ws() ? true : false);
    VkResult wr = vk->wait_for_fences(RDNA4R.dev, 1u, &fence, VK_TRUE, waitNs);
    if (wr == VK_SUCCESS) {
        rdna4_fence_give(fence);
        return YES;
    }
    _gpuRetireUnresolved = YES;
    if (_hasIOSWritebacks || _hasIOSUploads) {
        gm_cb_handle_unresolved_ios_timeout(self, wr);
    } else if (wr == VK_ERROR_DEVICE_LOST) {
        rdna4_quarantine(self, wr);
    } else if (RDNA4R.seqnoPage.attached) {
        bool hung = false, poisoned = false;
        if (gm_seqno_page_is_faulted(&RDNA4R.seqnoPage, &hung, &poisoned) && hung) {
            rdna4_quarantine(self, VK_ERROR_DEVICE_LOST);
        }
    }
    /* Keep unresolved fence leaked rather than falling back to unbounded queue_wait_idle. */
    return NO;
}

- (BOOL)rdna4SubmitAndWaitSingleCmd:(VkCommandBuffer)cmd GM_OBJC_DIRECT {
    return [self rdna4SubmitAndWaitSingleCmd:cmd isCompute:NO];
}

- (void)rdna4ReleaseSubmissionOrder GM_OBJC_DIRECT {
    if (_q) pthread_mutex_lock(&_q->_commitMu);
    if (_eventSegmentsTracked) {
        _eventSegmentsTracked = NO;
        if (_q) gm_cmd_sched_event_segments_end(&_q->_sched);
    }
    dispatch_group_t grp = _submissionOrder;
    _submissionOrder = nil;
    if (grp) {
        if (_q && _q->_lastOrderedCommit == self) _q->_lastOrderedCommit = nil;
        dispatch_group_leave(grp);
    }
    if (_q) {
        gm_cb_open_enqueue_gate_locked(self);
        pthread_mutex_unlock(&_q->_commitMu);
    }
}

/* Submits a single event-segment VkCommandBuffer chained strictly via Vulkan timeline
 * semaphores (zero VkFence allocation, zero synchronous vkWaitForFences CPU stall). */
- (BOOL)rdna4SubmitSingleCmdTimeline:(VkCommandBuffer)cmd
                           isCompute:(BOOL)isCompute
                       extraWaitSems:(const VkSemaphore *)ewSems
                       extraWaitVals:(const uint64_t *)ewVals
                      extraWaitCount:(uint32_t)ewCount
                        extraSigSems:(const VkSemaphore *)esSems
                        extraSigVals:(const uint64_t *)esVals
                       extraSigCount:(uint32_t)esCount
                           outSigVal:(uint64_t *)outSigVal GM_OBJC_DIRECT {
    if (outSigVal) *outSigVal = 0ull;
    if (cmd == VK_NULL_HANDLE || !RDNA4R.ok) return YES;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->queue_submit || !_q) return NO;

    const BOOL useComp = (isCompute && RDNA4R.asyncComputeOn && RDNA4R.coreDev.compute_q != VK_NULL_HANDLE);
    VkSemaphore qSem = useComp ? _q->_sched.compute_timeline : _q->_sched.gfx_timeline;
    if (qSem == VK_NULL_HANDLE) return NO;

    VkSemaphore azSem = VK_NULL_HANDLE;
    uint64_t azVal = 0ull;
    if (useComp) {
        BOOL needCpuDrain = NO;
        if (!rdna4_mem_zero_get_gpu_wait(&azSem, &azVal, NULL, &needCpuDrain) && needCpuDrain) {
            rdna4_mem_zero_drain();
        }
    }

    (void)gm_bytes_ring_flush_bar0_if_dirty(&_bytesRing);

    pthread_mutex_lock(&_q->_commitMu);
    if (useComp) rdna4_compute_qlock();
    else rdna4_qlock();

    VkSemaphore waitSems[RDNA4N_TIMELINE_MAX_DEPS];
    uint64_t waitVals[RDNA4N_TIMELINE_MAX_DEPS];
    VkPipelineStageFlags waitStages[RDNA4N_TIMELINE_MAX_DEPS];
    uint32_t nw = 0u;
    const VkPipelineStageFlags allStage = useComp
        ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
        : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    uint64_t gfxSeq = atomic_load_explicit(&_q->_sched.gfx_signal_seq, memory_order_acquire);
    uint64_t compSeq = atomic_load_explicit(&_q->_sched.compute_signal_seq, memory_order_acquire);
    VkSemaphore crossSem = VK_NULL_HANDLE;
    uint64_t crossVal = 0ull;
    if (gm_cmd_sched_select_cross_ring_wait(
            useComp ? true : false,
            gfxSeq, _q->_sched.gfx_timeline,
            compSeq, _q->_sched.compute_timeline,
            &crossSem, &crossVal)) {
        waitSems[nw] = crossSem;
        waitVals[nw] = crossVal;
        waitStages[nw] = allStage;
        nw++;
    }
    if (useComp && azSem != VK_NULL_HANDLE && azVal != 0ull && nw < RDNA4N_TIMELINE_MAX_DEPS) {
        waitSems[nw] = azSem;
        waitVals[nw] = azVal;
        waitStages[nw] = allStage;
        nw++;
    }
    /* Reserve 1 dep slot for RADV's local queue_syncobj so kernel submitTimeline
     * never overflows RDNA4N_TIMELINE_MAX_DEPS (8) and rejects with -EINVAL (-22). */
    const uint32_t maxTlDeps = RDNA4N_TIMELINE_MAX_DEPS - 1u;
    for (uint32_t ei = 0u; ei < _core.ext_wait_count; ++ei) {
        VkSemaphore es = _core.ext_wait_sems[ei];
        uint64_t ev = _core.ext_wait_vals[ei];
        if (es == VK_NULL_HANDLE || ev == 0ull) continue;
        BOOL dup = NO;
        for (uint32_t j = 0u; j < nw; ++j) {
            if (waitSems[j] == es) {
                if (ev > waitVals[j]) waitVals[j] = ev;
                dup = YES;
                break;
            }
        }
        if (dup) continue;
        if (nw >= maxTlDeps) {
            if (useComp) rdna4_compute_qunlock();
            else rdna4_qunlock();
            pthread_mutex_unlock(&_q->_commitMu);
            return NO;
        }
        VkPipelineStageFlags st = _core.ext_wait_stages[ei] ? _core.ext_wait_stages[ei] : allStage;
        if (useComp) {
            st &= ~(VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
                    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                    VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT);
            if (st == 0u) st = allStage;
        }
        waitSems[nw] = es;
        waitVals[nw] = ev;
        waitStages[nw] = st;
        nw++;
    }
    for (uint32_t wi = 0u; wi < ewCount; ++wi) {
        VkSemaphore ws = ewSems ? ewSems[wi] : VK_NULL_HANDLE;
        uint64_t wv = ewVals ? ewVals[wi] : 0ull;
        if (ws == VK_NULL_HANDLE || wv == 0ull) continue;
        BOOL dup = NO;
        for (uint32_t j = 0u; j < nw; ++j) {
            if (waitSems[j] == ws) {
                if (wv > waitVals[j]) waitVals[j] = wv;
                dup = YES;
                break;
            }
        }
        if (dup) continue;
        if (nw >= maxTlDeps) {
            if (useComp) rdna4_compute_qunlock();
            else rdna4_qunlock();
            pthread_mutex_unlock(&_q->_commitMu);
            return NO;
        }
        waitSems[nw] = ws;
        waitVals[nw] = wv;
        waitStages[nw] = allStage;
        nw++;
    }

    VkSemaphore sigSems[RDNA4N_TIMELINE_MAX_DEPS];
    uint64_t sigVals[RDNA4N_TIMELINE_MAX_DEPS];
    uint32_t ns = 0u;
    uint64_t qSigVal = useComp
        ? (atomic_fetch_add_explicit(&_q->_sched.compute_signal_seq, 1ull, memory_order_acq_rel) + 1ull)
        : (atomic_fetch_add_explicit(&_q->_sched.gfx_signal_seq, 1ull, memory_order_acq_rel) + 1ull);
    sigSems[ns] = qSem;
    sigVals[ns] = qSigVal;
    ns++;
    for (uint32_t si_i = 0u; si_i < esCount && ns < maxTlDeps; ++si_i) {
        VkSemaphore ss = esSems ? esSems[si_i] : VK_NULL_HANDLE;
        uint64_t sv = esVals ? esVals[si_i] : 0ull;
        if (ss == VK_NULL_HANDLE || sv == 0ull) continue;
        if (vk->get_semaphore_counter_value) {
            uint64_t curVk = 0ull;
            if (vk->get_semaphore_counter_value(RDNA4R.dev, ss, &curVk) == VK_SUCCESS && curVk >= sv) {
                continue;
            }
        }
        BOOL dup = NO;
        for (uint32_t j = 0u; j < ns; ++j) {
            if (sigSems[j] == ss) {
                if (sv > sigVals[j]) sigVals[j] = sv;
                dup = YES;
                break;
            }
        }
        if (dup) continue;
        sigSems[ns] = ss;
        sigVals[ns] = sv;
        ns++;
    }

    VkTimelineSemaphoreSubmitInfo tsi = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = nw,
        .pWaitSemaphoreValues = nw ? waitVals : NULL,
        .signalSemaphoreValueCount = ns,
        .pSignalSemaphoreValues = sigVals,
    };
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &tsi,
        .waitSemaphoreCount = nw,
        .pWaitSemaphores = nw ? waitSems : NULL,
        .pWaitDstStageMask = nw ? waitStages : NULL,
        .commandBufferCount = 1u,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = ns,
        .pSignalSemaphores = sigSems,
    };

    if (RDNA4R.coreDev.bar.full_bar || RDNA4R.coreDev.bar.shared_vram_mode != GM_SHARED_VRAM_FORCE_OFF) gm_wc_sfence();
    VkResult sr = vk->queue_submit(useComp ? RDNA4R.coreDev.compute_q : RDNA4R.q, 1u, &si, VK_NULL_HANDLE);
    if (sr == VK_ERROR_OUT_OF_HOST_MEMORY || sr == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        atomic_fetch_sub_explicit(useComp ? &_q->_sched.compute_signal_seq : &_q->_sched.gfx_signal_seq,
                                  1ull, memory_order_acq_rel);
    }
    if (useComp) rdna4_compute_qunlock();
    else rdna4_qunlock();
    if (sr == VK_SUCCESS) {
        [_q rdna4NoteQueueSubmittedCompute:useComp];
    }
    pthread_mutex_unlock(&_q->_commitMu);
    if (sr != VK_SUCCESS) {
        if (sr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(self, sr);
        return NO;
    }
    _core.ext_wait_count = 0u;
    if (outSigVal) *outSigVal = qSigVal;
    return YES;
}

static BOOL gm_cb_await_fence_waits(RDNA4CommandBuffer *cb, NSArray<RDNA4FenceCheckpoint *> *waits) {
    if (!cb || !waits || waits.count == 0u) return YES;
    const uint64_t timeoutNs = rdna4_is_ws() ? UINT64_C(5000000000) : UINT64_C(10000000000);
    for (RDNA4FenceCheckpoint *cp in waits) {
        VkSemaphore fSem = VK_NULL_HANDLE;
        uint64_t fVal = 0ull;
        int wr = [cp rdna4AwaitSubmittedOrCompleteSem:&fSem val:&fVal timeoutNs:timeoutNs];
        if (wr == -1) {
            [cb rdna4Fail:@"Wait on failed MTLFence checkpoint"];
            return NO;
        }
        if (wr == -2) {
            [cb rdna4Fail:rdna4_err(52, @"Timed out waiting for MTLFence producer submission")];
            return NO;
        }
        if (wr == 1 && fSem != VK_NULL_HANDLE && fVal != 0ull) {
            if (!gm_cb_add_ext_timeline_wait(&cb->_core, fSem, fVal, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)) {
                if (RDNA4R.ok && RDNA4R.coreDev.vk.wait_semaphores) {
                    VkSemaphoreWaitInfo wi = {
                        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                        .semaphoreCount = 1u,
                        .pSemaphores = &fSem,
                        .pValues = &fVal,
                    };
                    VkResult vkr = RDNA4R.coreDev.vk.wait_semaphores(RDNA4R.dev, &wi, timeoutNs);
                    if (vkr == VK_ERROR_DEVICE_LOST) {
                        rdna4_quarantine(cb, vkr);
                        return NO;
                    }
                    if (vkr != VK_SUCCESS) {
                        [cb rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"MTLFence timeline wait failed: %d", vkr])];
                        return NO;
                    }
                }
            }
        }
    }
    return YES;
}

static void gm_cb_publish_fence_updates(RDNA4CommandBuffer *cb, NSArray<RDNA4FenceCheckpoint *> *updates,
                                        VkSemaphore sem, uint64_t val) {
    if (!cb || !updates || updates.count == 0u || sem == VK_NULL_HANDLE || val == 0ull) return;
    for (RDNA4FenceCheckpoint *cp in updates) {
        [cp rdna4PublishGpuSignalSem:sem val:val queue:cb->_q];
    }
}

static void gm_cb_complete_fence_updates(NSArray<RDNA4FenceCheckpoint *> *updates, BOOL ok, int faultCode) {
    if (!updates || updates.count == 0u) return;
    for (RDNA4FenceCheckpoint *cp in updates) {
        [cp rdna4CompleteWithOk:ok fault:faultCode];
    }
}

static void gm_cb_submitted(RDNA4CommandBuffer *cb);

- (void)rdna4FireDeferredEventScheduledHandlers GM_OBJC_DIRECT {
    NSArray *handlers = nil;
    dispatch_semaphore_t schedSem = nil;
    pthread_mutex_lock(&_retireMu);
    if (!_scheduleAfterPublish && !_encErr) {
        if (_core.status < GM_CB_STATUS_SCHEDULED) {
            _core.status = GM_CB_STATUS_SCHEDULED;
        }
        if (_scheduledHandlers.count > 0u) {
            handlers = [_scheduledHandlers copy];
            [_scheduledHandlers removeAllObjects];
            schedSem = dispatch_semaphore_create(0);
            _schedDoneSem = schedSem;
        }
    }
    pthread_mutex_unlock(&_retireMu);
    gm_cb_submitted(self);
    if (handlers.count) {
        dispatch_async(gm_cb_submit_qos_queue(), ^{
            pthread_mutex_lock(&self->_retireMu);
            self->_schedThread = pthread_self();
            pthread_mutex_unlock(&self->_retireMu);
            for (MTLCommandBufferHandler h in handlers) h((id<MTLCommandBuffer>)self);
            pthread_mutex_lock(&self->_retireMu);
            self->_schedThread = NULL;
            pthread_mutex_unlock(&self->_retireMu);
            dispatch_semaphore_signal(schedSem);
        });
    }
}

- (void)rdna4ExecuteEventSegmentsAsync GM_OBJC_DIRECT {
    const BOOL tlCapable = (RDNA4R.ok && RDNA4R.timelineSync.capable &&
                            RDNA4R.coreDev.feats.timeline_semaphore && _q != nil) ? YES : NO;
    const BOOL cbHasNonIoAccelIosWrite = gm_cb_has_non_ioaccel_ios_write(self);
    if (!tlCapable && _core.ext_wait_count > 0u) {
        if (![self rdna4DrainExtWaitsCpu]) {
            [self rdna4Fail:rdna4_err(52, @"external timeline wait failed for event CB")];
            [self rdna4FailAllEventSegmentSignalsFrom:0];
            [self rdna4RetireCompleted];
            return;
        }
    }
    uint64_t lastChainedSigVal = 0ull;
    BOOL lastChainedIsCompute = NO;

    if (_uploadVk != VK_NULL_HANDLE) {
        BOOL upComp = (_uploadPool == (_q ? _q->_compPool : VK_NULL_HANDLE) && _uploadPool != VK_NULL_HANDLE);
        if (![self rdna4SubmitAndWaitSingleCmd:_uploadVk isCompute:upComp]) {
            [self rdna4Fail:rdna4_err(52, @"managed upload submit failed for event CB")];
            [self rdna4FailAllEventSegmentSignalsFrom:0];
            [self rdna4RetireCompleted];
            return;
        }
    }
    if (_linearInitVk != VK_NULL_HANDLE) {
        BOOL linComp = (_linearInitPool == (_q ? _q->_compPool : VK_NULL_HANDLE) && _linearInitPool != VK_NULL_HANDLE);
        BOOL linHasQSem = tlCapable && ((linComp && RDNA4R.asyncComputeOn && RDNA4R.coreDev.compute_q != VK_NULL_HANDLE)
            ? (_q->_sched.compute_timeline != VK_NULL_HANDLE)
            : (_q->_sched.gfx_timeline != VK_NULL_HANDLE));
        BOOL linOk = linHasQSem
            ? [self rdna4SubmitSingleCmdTimeline:_linearInitVk isCompute:linComp
                                   extraWaitSems:NULL extraWaitVals:NULL extraWaitCount:0u
                                    extraSigSems:NULL extraSigVals:NULL extraSigCount:0u
                                       outSigVal:&lastChainedSigVal]
            : [self rdna4SubmitAndWaitSingleCmd:_linearInitVk isCompute:linComp];
        if (!linOk) {
            [self rdna4Fail:rdna4_err(52, @"linear init submit failed for event CB")];
            [self rdna4FailAllEventSegmentSignalsFrom:0];
            [self rdna4RetireCompleted];
            return;
        }
        if (linHasQSem) lastChainedIsCompute = (linComp && RDNA4R.asyncComputeOn && RDNA4R.coreDev.compute_q != VK_NULL_HANDLE);
        for (RDNA4Texture *t in _linearInitTextures) [t rdna4LinearDidSubmit];
    }
    for (NSUInteger i = 0; i < _eventSegments.count; ++i) {
        RDNA4CommandSegment *seg = _eventSegments[i];
        if (seg->fenceWaits.count > 0u) {
            if (!gm_cb_await_fence_waits(self, seg->fenceWaits)) {
                [self rdna4FailAllEventSegmentSignalsFrom:i];
                [self rdna4RetireCompleted];
                return;
            }
        }
        const BOOL useComp = (seg->_isCompute && RDNA4R.asyncComputeOn && RDNA4R.coreDev.compute_q != VK_NULL_HANDLE);
        const BOOL hasQSem = tlCapable && (useComp
            ? (_q->_sched.compute_timeline != VK_NULL_HANDLE)
            : (_q->_sched.gfx_timeline != VK_NULL_HANDLE));

        BOOL hasLaterActiveWork = NO;
        for (NSUInteger j = i + 1u; j < _eventSegments.count; ++j) {
            RDNA4CommandSegment *nxt = _eventSegments[j];
            if (nxt && (nxt->waits.count > 0u || nxt->fenceWaits.count > 0u ||
                        nxt->hostOnly || nxt->_vk != VK_NULL_HANDLE ||
                        (nxt->iosUploads && nxt->iosUploads.count > 0u))) {
                hasLaterActiveWork = YES;
                break;
            }
        }
        BOOL hasUnchainableSharedSignal = NO;
        BOOL canGpuChainSignals = (seg->signals.count <= 4u);
        for (NSArray *sig in seg->signals) {
            if (sig.count < 2) continue;
            if (rdna4_event_is_shared(sig[0])) {
                if (!rdna4_shared_event_timeline_enabled() ||
                    rdna4_event_vk_timeline(sig[0]) == VK_NULL_HANDLE) {
                    hasUnchainableSharedSignal = YES;
                    canGpuChainSignals = NO;
                }
            } else if (canGpuChainSignals && rdna4_event_vk_timeline(sig[0]) == VK_NULL_HANDLE) {
                canGpuChainSignals = NO;
            }
        }
        const BOOL hasMidNonIoAccelIosPublish = (seg->signals.count > 0u && cbHasNonIoAccelIosWrite) ? YES : NO;

        const gm_event_seg_submit_mode_t mode = gm_event_seg_plan_submit(
            tlCapable ? true : false,
            hasQSem ? true : false,
            seg->_vk != VK_NULL_HANDLE,
            seg->hostOnly ? true : false,
            hasLaterActiveWork ? true : false,
            hasUnchainableSharedSignal ? true : false,
            seg->iosWritebacks.count > 0u,
            hasMidNonIoAccelIosPublish ? true : false,
            canGpuChainSignals ? true : false);

        /* GPU-to-GPU timeline waits chain directly via VkTimelineSemaphoreSubmitInfo
         * for plain MTLEvent and same-process GPU-produced MTLSharedEvent when no CPU
         * IOSurface capture depends on the wait first. */
        VkSemaphore gpuWaitSems[4];
        uint64_t gpuWaitVals[4];
        uint32_t nGpuWaits = 0u;
        BOOL usedGpuWaits = NO;
        const uint32_t maxWaitBudget = RDNA4N_TIMELINE_MAX_DEPS - 1u;
        if (mode != GM_EVSEG_SUBMIT_SYNC_WAIT && seg->waits.count > 0u &&
            (!seg->iosUploads || seg->iosUploads.count == 0u) && seg->waits.count <= 4u) {
            BOOL allOk = YES;
            for (NSArray *w in seg->waits) {
                if (w.count < 2) continue;
                id ev = w[0];
                uint64_t val = [w[1] unsignedLongLongValue];
                uint64_t timeoutNs = (w.count >= 3) ? [w[2] unsignedLongLongValue] : UINT64_C(5000000000);
                if (rdna4_event_is_shared(ev)) {
                    VkSemaphore ws = VK_NULL_HANDLE;
                    BOOL alreadySat = NO;
                    if (!rdna4_event_prepare_gpu_wait(ev, val, timeoutNs, &ws, &alreadySat)) {
                        allOk = NO;
                        break;
                    }
                    if (!alreadySat && ws != VK_NULL_HANDLE) {
                        gpuWaitSems[nGpuWaits] = ws;
                        gpuWaitVals[nGpuWaits] = val;
                        nGpuWaits++;
                    }
                } else {
                    VkSemaphore ws = rdna4_event_vk_timeline(ev);
                    if (ws == VK_NULL_HANDLE) { allOk = NO; break; }
                    gpuWaitSems[nGpuWaits] = ws;
                    gpuWaitVals[nGpuWaits] = val;
                    nGpuWaits++;
                }
            }
            if (allOk && (nGpuWaits + _core.ext_wait_count + 2u > maxWaitBudget)) {
                allOk = NO;
            }
            usedGpuWaits = allOk;
            if (!usedGpuWaits) nGpuWaits = 0u;
        }

        /* Always resync ioaccel_vram textures after an event wait — including when
         * usedGpuWaits == YES (e.g., alreadySat == YES after a CPU/cross-process
         * write between encode and submit) — and fall back if extra shadow waits
         * exceed the timeline wait budget. */
        if (usedGpuWaits) {
            [self rdna4ResyncIOAccelSharedTexturesAfterWait];
            if (seg->_vk != VK_NULL_HANDLE) {
                [self rdna4FenceIOAccelWriteTargetsBeforeSubmit];
            }
            if (nGpuWaits + _core.ext_wait_count + 2u > maxWaitBudget) {
                usedGpuWaits = NO;
                nGpuWaits = 0u;
            }
        }
        if (!usedGpuWaits && seg->waits.count) {
            if (![self rdna4AwaitEventList:seg->waits]) {
                [self rdna4FailAllEventSegmentSignalsFrom:i];
                [self rdna4RetireCompleted];
                return;
            }
            [self rdna4ResyncIOAccelSharedTexturesAfterWait];
            if (seg->_vk != VK_NULL_HANDLE) {
                [self rdna4FenceIOAccelWriteTargetsBeforeSubmit];
            }
        } else if (!usedGpuWaits && seg->_vk != VK_NULL_HANDLE) {
            [self rdna4FenceIOAccelWriteTargetsBeforeSubmit];
        }
        if (seg->iosUploads && !rdna4_ios_capture_uploads(seg)) {
            [self rdna4Fail:rdna4_err(51, @"IOSurface upload after event wait failed")];
            [self rdna4FailAllEventSegmentSignalsFrom:i];
            [self rdna4RetireCompleted];
            return;
        }

        if (mode == GM_EVSEG_SUBMIT_ASYNC_TAIL) {
            const BOOL hasTailIosWriteback =
                (seg->iosWritebacks.count > 0u || (_iosWritebacks && _iosWritebacks.count > 0u)) ? YES : NO;
            const BOOL canGpuSigShared = gm_event_seg_can_gpu_signal_shared(
                mode,
                hasTailIosWriteback ? true : false,
                (cbHasNonIoAccelIosWrite || hasMidNonIoAccelIosPublish) ? true : false) ? YES : NO;
            VkSemaphore gpuSigSems[4];
            uint64_t gpuSigVals[4];
            uint32_t nGpuSigs = 0u;
            id tailSharedEv[4];
            uint64_t tailSharedVal[4];
            uint32_t nTailShared = 0u;
            for (NSUInteger j = i; j < _eventSegments.count; ++j) {
                RDNA4CommandSegment *tailSeg = _eventSegments[j];
                for (NSArray *sig in tailSeg->signals) {
                    if (sig.count < 2) continue;
                    [_pendingEventSignals addObject:sig];
                    const BOOL isShared = rdna4_event_is_shared(sig[0]);
                    const uint64_t sv = [sig[1] unsignedLongLongValue];
                    if (isShared && !canGpuSigShared) {
                        [self rdna4CancelCommittedSharedSignal:sig[0] value:sv];
                        continue;
                    }
                    VkSemaphore ss = VK_NULL_HANDLE;
                    if (nGpuSigs < 4u && rdna4_event_prepare_gpu_signal(sig[0], sv, &ss)) {
                        gpuSigSems[nGpuSigs] = ss;
                        gpuSigVals[nGpuSigs] = sv;
                        nGpuSigs++;
                        if (isShared && nTailShared < 4u) {
                            tailSharedEv[nTailShared] = sig[0];
                            tailSharedVal[nTailShared] = sv;
                            nTailShared++;
                        }
                    } else if (isShared) {
                        [self rdna4CancelCommittedSharedSignal:sig[0] value:sv];
                    }
                }
                [tailSeg->signals removeAllObjects];
            }
            if (!canGpuSigShared) {
                [self rdna4ReleaseCommittedSharedSignals];
            }
            if (seg->iosWritebacks.count) {
                if (!_iosWritebacks) _iosWritebacks = [NSMapTable strongToStrongObjectsMapTable];
                for (RDNA4Texture *t in seg->iosWritebacks.keyEnumerator) {
                    [_iosWritebacks setObject:[seg->iosWritebacks objectForKey:t] forKey:t];
                }
                seg->iosWritebacks = nil;
                _pendingTailIOSWritebackPublish = YES;
            }
            uint64_t tailSigVal = 0ull;
            if (![self rdna4SubmitSingleCmdTimeline:seg->_vk isCompute:seg->_isCompute
                                      extraWaitSems:gpuWaitSems extraWaitVals:gpuWaitVals extraWaitCount:nGpuWaits
                                       extraSigSems:gpuSigSems extraSigVals:gpuSigVals extraSigCount:nGpuSigs
                                          outSigVal:&tailSigVal]) {
                [self rdna4Fail:rdna4_err(52, @"event segment timeline submit failed")];
                [self rdna4RetireCompleted];
                return;
            }
            _core.signal_val = tailSigVal;
            _core.uses_compute_queue = useComp ? true : false;
            {
                VkSemaphore tailSem = useComp ? _q->_sched.compute_timeline : _q->_sched.gfx_timeline;
                for (NSUInteger j = i; j < _eventSegments.count; ++j) {
                    RDNA4CommandSegment *tailSeg = _eventSegments[j];
                    if (tailSeg->fenceUpdates.count > 0u) {
                        gm_cb_publish_fence_updates(self, tailSeg->fenceUpdates, tailSem, tailSigVal);
                        [tailSeg->fenceUpdates removeAllObjects];
                    }
                }
            }
            if (!_pser) _pser = gm_memory_pool_next_serial(&RDNA4P.core);
            gm_cb_end_encode_tracking(self, NO);
            if (_dbRecToken != 0ull) {
                (void)gm_db_commit_recording(&RDNA4R.descBufMgr, _dbRecToken, _pser);
                _dbRecToken = 0ull;
            }
            gm_hotpath_note_submit_serial(&RDNA4R.hotpathRouter, _pser);
            gm_cb_res_sync_commit(&_resSyncList, _pser);
            if (_ioAccelWrittenTextures.count > 0u) {
                const uint32_t pubKh = useComp
                    ? _q->_sched.compute_tl_khandle : _q->_sched.gfx_tl_khandle;
                if (pubKh == 0u || tailSigVal == 0ull ||
                    ![self rdna4PublishIOAccelSharedWritesWithSyncobj:pubKh fenceValue:tailSigVal]) {
                    _scheduleAfterPublish = YES;
                    _hasNonVsIOSWrite = YES;
                }
            }
            /* Publish shared-VRAM writes strictly BEFORE waking shared-event waiters
             * or firing deferred scheduledHandlers (CALayer commit -> WindowServer). */
            for (uint32_t si = 0u; si < nTailShared; ++si) {
                [self rdna4MarkSharedSignalSubmitted:tailSharedEv[si] value:tailSharedVal[si]];
            }
            atomic_store_explicit(&_eventSegmentsSubmitted, true, memory_order_release);
            [self rdna4FireDeferredEventScheduledHandlers];
            /* All Vulkan work for this CB is now queued in FIFO order on _q: release
             * _submissionOrder immediately so subsequent waitUntilScheduled callers never
             * stall behind GPU execution, and retire asynchronously on the queue timeline. */
            [_q rdna4EnqueueTimelineRetire:self signalVal:tailSigVal isCompute:useComp];
            [self rdna4ReleaseSubmissionOrder];
            return;
        }

        if (mode == GM_EVSEG_SUBMIT_GPU_CHAIN) {
            VkSemaphore gpuSigSems[4];
            uint64_t gpuSigVals[4];
            uint32_t nGpuSigs = 0u;
            id midSharedEv[4];
            uint64_t midSharedVal[4];
            uint32_t nMidShared = 0u;
            for (NSArray *sig in seg->signals) {
                if (sig.count < 2) continue;
                [_pendingEventSignals addObject:sig];
                const BOOL isShared = rdna4_event_is_shared(sig[0]);
                const uint64_t sv = [sig[1] unsignedLongLongValue];
                VkSemaphore ss = VK_NULL_HANDLE;
                if (nGpuSigs < 4u && rdna4_event_prepare_gpu_signal(sig[0], sv, &ss)) {
                    gpuSigSems[nGpuSigs] = ss;
                    gpuSigVals[nGpuSigs] = sv;
                    nGpuSigs++;
                    if (isShared && nMidShared < 4u) {
                        midSharedEv[nMidShared] = sig[0];
                        midSharedVal[nMidShared] = sv;
                        nMidShared++;
                    }
                } else if (isShared) {
                    [self rdna4CancelCommittedSharedSignal:sig[0] value:sv];
                }
            }
            [seg->signals removeAllObjects];
            uint64_t chainSigVal = 0ull;
            if (![self rdna4SubmitSingleCmdTimeline:seg->_vk isCompute:seg->_isCompute
                                      extraWaitSems:gpuWaitSems extraWaitVals:gpuWaitVals extraWaitCount:nGpuWaits
                                       extraSigSems:gpuSigSems extraSigVals:gpuSigVals extraSigCount:nGpuSigs
                                          outSigVal:&chainSigVal]) {
                [self rdna4Fail:rdna4_err(52, @"chained event segment timeline submit failed")];
                [self rdna4FailAllEventSegmentSignalsFrom:i + 1u];
                [self rdna4RetireCompleted];
                return;
            }
            if (seg->fenceUpdates.count > 0u) {
                VkSemaphore chainSem = useComp ? _q->_sched.compute_timeline : _q->_sched.gfx_timeline;
                gm_cb_publish_fence_updates(self, seg->fenceUpdates, chainSem, chainSigVal);
                [seg->fenceUpdates removeAllObjects];
            }
            if (_ioAccelWrittenTextures.count > 0u) {
                const uint32_t pubKh = useComp
                    ? _q->_sched.compute_tl_khandle : _q->_sched.gfx_tl_khandle;
                [self rdna4PublishMidChainIOAccelWritesWithSyncobj:pubKh fenceValue:chainSigVal];
            }
            for (uint32_t si = 0u; si < nMidShared; ++si) {
                [self rdna4MarkSharedSignalSubmitted:midSharedEv[si] value:midSharedVal[si]];
                rdna4_event_propagate_gpu_signal_async(midSharedEv[si], midSharedVal[si]);
            }
            lastChainedSigVal = chainSigVal;
            lastChainedIsCompute = useComp;
            continue;
        }

        [self rdna4CancelCommittedSharedSignalsForSegment:seg];

        if (seg->hostOnly) {
            if (_core.ext_wait_count > 0u && ![self rdna4DrainExtWaitsCpu]) {
                [self rdna4Fail:rdna4_err(52, @"external timeline wait before host action failed")];
                [self rdna4FailAllEventSegmentSignalsFrom:i];
                [self rdna4RetireCompleted];
                return;
            }
            if (lastChainedSigVal != 0ull) {
                if (![self rdna4WaitTimelineVal:lastChainedSigVal onComputeQueue:lastChainedIsCompute]) {
                    [self rdna4Fail:rdna4_err(52, @"chained segment wait before host action failed")];
                    [self rdna4FailAllEventSegmentSignalsFrom:i];
                    [self rdna4RetireCompleted];
                    return;
                }
                lastChainedSigVal = 0ull;
            }
            NSError *actErr = nil;
            BOOL ok = seg->hostAction ? seg->hostAction(&actErr) : YES;
            seg->hostAction = nil;
            if (!ok) {
                [self rdna4Fail:actErr ?: rdna4_err(66, @"ordered host action failed")];
                [self rdna4FailAllEventSegmentSignalsFrom:i];
                [self rdna4RetireCompleted];
                return;
            }
            if (seg->fenceUpdates.count > 0u) {
                gm_cb_complete_fence_updates(seg->fenceUpdates, YES, 0);
                [seg->fenceUpdates removeAllObjects];
            }
        } else if (seg->_vk != VK_NULL_HANDLE) {
            if (lastChainedSigVal != 0ull) {
                if (![self rdna4WaitTimelineVal:lastChainedSigVal onComputeQueue:lastChainedIsCompute]) {
                    [self rdna4Fail:rdna4_err(52, @"chained segment wait before sync segment failed")];
                    [self rdna4FailAllEventSegmentSignalsFrom:i];
                    [self rdna4RetireCompleted];
                    return;
                }
                lastChainedSigVal = 0ull;
            }
            if (![self rdna4SubmitAndWaitSingleCmd:seg->_vk isCompute:seg->_isCompute]) {
                [self rdna4Fail:rdna4_err(52, @"event segment GPU submit/wait failed")];
                [self rdna4FailAllEventSegmentSignalsFrom:i];
                [self rdna4RetireCompleted];
                return;
            }
            lastChainedSigVal = 0ull;
            if (seg->iosUploads) rdna4_ios_retire_uploads(seg);
            if (seg->iosWritebacks.count) {
                if (_priorIOSurfaceHandoff)
                    dispatch_group_wait(_priorIOSurfaceHandoff, DISPATCH_TIME_FOREVER);
                if (!gm_cb_publish_iosurface_staging(self, seg->iosWritebacks, YES)) {
                    [self rdna4FailAllEventSegmentSignalsFrom:i];
                    [self rdna4RetireCompleted];
                    return;
                }
                /* Mid-segment publish already copied and cleared seg->iosWritebacks (and
                 * removed matching keys from _iosWritebacks); do not re-add them so final
                 * rdna4RetireCompleted never performs a duplicate CPU copy. */
                seg->iosWritebacks = nil;
            }
            if (seg->fenceUpdates.count > 0u) {
                gm_cb_complete_fence_updates(seg->fenceUpdates, YES, 0);
                [seg->fenceUpdates removeAllObjects];
            }
        } else if (seg->fenceUpdates.count > 0u) {
            if (lastChainedSigVal != 0ull && _q) {
                VkSemaphore prevSem = lastChainedIsCompute ? _q->_sched.compute_timeline : _q->_sched.gfx_timeline;
                gm_cb_publish_fence_updates(self, seg->fenceUpdates, prevSem, lastChainedSigVal);
            } else {
                gm_cb_complete_fence_updates(seg->fenceUpdates, YES, 0);
            }
            [seg->fenceUpdates removeAllObjects];
        }
        if (seg->signals.count && _iow.count) {
            _pser = _pser ? _pser : gm_memory_pool_next_serial(&RDNA4P.core);
            gm_cb_publish_iosurfaces(self, _iow, _iosWritebacks);
            BOOL moreWork = NO;
            for (NSUInteger j = i + 1u; j < _eventSegments.count; ++j) {
                RDNA4CommandSegment *nxt = _eventSegments[j];
                if (nxt && (nxt->_vk != VK_NULL_HANDLE || nxt->hostOnly)) { moreWork = YES; break; }
            }
            if (!moreWork) _iowPublished = YES;
        }
        if (seg->signals.count && _core.ext_wait_count > 0u) {
            if (![self rdna4DrainExtWaitsCpu]) {
                [self rdna4Fail:rdna4_err(52, @"external timeline wait before event signal failed")];
                [self rdna4FailAllEventSegmentSignalsFrom:i];
                [self rdna4RetireCompleted];
                return;
            }
        }
        if (seg->signals.count && lastChainedSigVal != 0ull) {
            (void)[self rdna4WaitTimelineVal:lastChainedSigVal onComputeQueue:lastChainedIsCompute];
            lastChainedSigVal = 0ull;
        }
        if (seg->signals.count && _ioAccelWrittenTextures.count > 0u) {
            for (RDNA4Texture *root in _ioAccelWrittenTextures) {
                (void)rdna4_ioaccel_res_publish_write(root, 0u, 0ull);
            }
        }
        for (NSArray *sig in seg->signals) {
            if (sig.count >= 2) {
                uint64_t sv = [sig[1] unsignedLongLongValue];
                rdna4_event_set_value(sig[0], sv);
                if (rdna4_event_is_shared(sig[0])) {
                    [self rdna4MarkSharedSignalSubmitted:sig[0] value:sv];
                }
            }
        }
        [seg->signals removeAllObjects];
    }
    if (!_pser) _pser = gm_memory_pool_next_serial(&RDNA4P.core);
    gm_cb_end_encode_tracking(self, NO);
    if (_dbRecToken != 0ull) {
        (void)gm_db_commit_recording(&RDNA4R.descBufMgr, _dbRecToken, _pser);
        _dbRecToken = 0ull;
    }
    gm_hotpath_note_submit_serial(&RDNA4R.hotpathRouter, _pser);
    gm_cb_res_sync_commit(&_resSyncList, _pser);
    if (lastChainedSigVal != 0ull && _q) {
        _core.signal_val = lastChainedSigVal;
        _core.uses_compute_queue = lastChainedIsCompute ? true : false;
        if (_ioAccelWrittenTextures.count > 0u) {
            const uint32_t pubKh = lastChainedIsCompute
                ? _q->_sched.compute_tl_khandle : _q->_sched.gfx_tl_khandle;
            if (pubKh == 0u ||
                ![self rdna4PublishIOAccelSharedWritesWithSyncobj:pubKh fenceValue:lastChainedSigVal]) {
                _scheduleAfterPublish = YES;
                _hasNonVsIOSWrite = YES;
            }
        }
        atomic_store_explicit(&_eventSegmentsSubmitted, true, memory_order_release);
        [self rdna4FireDeferredEventScheduledHandlers];
        [_q rdna4EnqueueTimelineRetire:self signalVal:lastChainedSigVal isCompute:lastChainedIsCompute];
        [self rdna4ReleaseSubmissionOrder];
        return;
    }
    [self rdna4RetireCompleted];
}

typedef struct {
    RDNA4CommandBuffer *cb;
    gm_cmd_sched_t     *sched;
    VkFence             activeFence;
    VkSemaphore         extraWaitSem;
    uint32_t            extraWaitKhandle;
} gm_cb_radv_seg_ctx_t;

static uint64_t gm_cb_next_tl_val(void *ctx, bool is_compute) {
    gm_cb_radv_seg_ctx_t *sc = (gm_cb_radv_seg_ctx_t *)ctx;
    if (!sc || !sc->sched) return 0ull;
    return is_compute
        ? (atomic_fetch_add_explicit(&sc->sched->compute_signal_seq, 1ull, memory_order_acq_rel) + 1ull)
        : (atomic_fetch_add_explicit(&sc->sched->gfx_signal_seq, 1ull, memory_order_acq_rel) + 1ull);
}

static int gm_cb_submit_radv_seg_timeline(void *ctx,
                                          VkCommandBuffer cmd,
                                          const radv_darwin_timeline_dep_v1 *waits,
                                          uint32_t num_waits,
                                          uint64_t sig_val) {
    gm_cb_radv_seg_ctx_t *sc = (gm_cb_radv_seg_ctx_t *)ctx;
    if (!sc || !sc->sched || !RDNA4R.ok || cmd == VK_NULL_HANDLE || sig_val == 0ull) return -1;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->queue_submit || sc->sched->gfx_timeline == VK_NULL_HANDLE) return -1;
    if (num_waits > RADV_DARWIN_PM4_MAX_DEPS) return -1;

    VkSemaphore waitSems[RADV_DARWIN_PM4_MAX_DEPS];
    uint64_t waitVals[RADV_DARWIN_PM4_MAX_DEPS];
    VkPipelineStageFlags waitStages[RADV_DARWIN_PM4_MAX_DEPS];
    uint32_t nw = 0u;
    for (uint32_t i = 0u; i < num_waits; ++i) {
        VkSemaphore wsem = VK_NULL_HANDLE;
        if (waits[i].syncobj_handle == sc->sched->compute_tl_khandle) {
            wsem = sc->sched->compute_timeline;
        } else if (waits[i].syncobj_handle == sc->sched->gfx_tl_khandle) {
            wsem = sc->sched->gfx_timeline;
        } else if (sc->extraWaitKhandle != 0u &&
                   waits[i].syncobj_handle == sc->extraWaitKhandle) {
            wsem = sc->extraWaitSem;
        }
        if (wsem == VK_NULL_HANDLE) return -1;
        waitSems[nw] = wsem;
        waitVals[nw] = waits[i].value;
        waitStages[nw] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        nw++;
    }

    VkSemaphore sigSem = sc->sched->gfx_timeline;
    VkTimelineSemaphoreSubmitInfo tsi = {
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = nw,
        .pWaitSemaphoreValues = nw ? waitVals : NULL,
        .signalSemaphoreValueCount = 1u,
        .pSignalSemaphoreValues = &sig_val,
    };
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &tsi,
        .waitSemaphoreCount = nw,
        .pWaitSemaphores = nw ? waitSems : NULL,
        .pWaitDstStageMask = nw ? waitStages : NULL,
        .commandBufferCount = 1u,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1u,
        .pSignalSemaphores = &sigSem,
    };
    if (sc->cb) (void)gm_bytes_ring_flush_bar0_if_dirty(&sc->cb->_bytesRing);
    gm_mutex_lock(&RDNA4R.coreDev.queue_mu);
    VkResult sr = vk->queue_submit(RDNA4R.coreDev.gfx_q, 1u, &si, VK_NULL_HANDLE);
    gm_mutex_unlock(&RDNA4R.coreDev.queue_mu);
    return (sr == VK_SUCCESS) ? 0 : -1;
}

static int gm_cb_submit_radv_seg(void *ctx, VkCommandBuffer cmd, uint64_t *out_wait_token) {
    gm_cb_radv_seg_ctx_t *sc = (gm_cb_radv_seg_ctx_t *)ctx;
    if (!sc || !RDNA4R.ok || cmd == VK_NULL_HANDLE) return -1;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->queue_submit) return -1;
    VkFence fence = VK_NULL_HANDLE;
    if (rdna4_fence_take(&fence) != VK_SUCCESS || fence == VK_NULL_HANDLE)
        return -1;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1u,
        .pCommandBuffers = &cmd,
    };
    if (sc->cb) (void)gm_bytes_ring_flush_bar0_if_dirty(&sc->cb->_bytesRing);
    gm_mutex_lock(&RDNA4R.coreDev.queue_mu);
    VkResult sr = vk->queue_submit(RDNA4R.coreDev.gfx_q, 1u, &si, fence);
    gm_mutex_unlock(&RDNA4R.coreDev.queue_mu);
    if (sr != VK_SUCCESS) {
        rdna4_fence_give(fence);
        return -1;
    }
    sc->activeFence = fence;
    if (out_wait_token) *out_wait_token = (uint64_t)(uintptr_t)fence;
    return 0;
}

static int gm_cb_wait_radv_seg(void *ctx, uint64_t wait_token) {
    gm_cb_radv_seg_ctx_t *sc = (gm_cb_radv_seg_ctx_t *)ctx;
    VkFence fence = (VkFence)(uintptr_t)wait_token;
    if (!RDNA4R.ok || fence == VK_NULL_HANDLE) return 0;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    VkResult wr = VK_ERROR_INITIALIZATION_FAILED;
    if (vk->wait_for_fences) {
        wr = vk->wait_for_fences(RDNA4R.dev, 1u, &fence, VK_TRUE, UINT64_C(5000000000));
    }
    if (wr == VK_SUCCESS) {
        rdna4_fence_give(fence);
    } else if (sc && (sc->cb->_hasIOSWritebacks || sc->cb->_hasIOSUploads)) {
        gm_cb_handle_unresolved_ios_timeout(sc->cb, wr);
    } else if (vk->destroy_fence) {
        vk->destroy_fence(RDNA4R.dev, fence, NULL);
    }
    if (sc && sc->activeFence == fence) sc->activeFence = VK_NULL_HANDLE;
    return (wr == VK_SUCCESS) ? 0 : -1;
}

static void gm_cb_submitted_locked(RDNA4CommandBuffer *cb) {
    if (!cb->_submissionOrder && cb->_q->_lastOrderedCommit == cb) cb->_q->_lastOrderedCommit = nil;
    if (!cb->_submissionPending) return;
    cb->_submissionPending = false;
    if (cb->_deferredSubmission) dispatch_group_leave(cb->_deferredSubmission);
    if (!cb->_submissionOrder) gm_cb_open_enqueue_gate_locked(cb);
}

static void gm_cb_submitted(RDNA4CommandBuffer *cb) {
    if (!cb->_q) return;
    pthread_mutex_lock(&cb->_q->_commitMu);
    gm_cb_submitted_locked(cb);
    pthread_mutex_unlock(&cb->_q->_commitMu);
}

static void gm_cb_wait_submission(RDNA4CommandBuffer *cb) {
    if (!cb->_submissionPending) return;
    pthread_mutex_lock(&cb->_q->_commitMu);
    dispatch_group_t group = cb->_submissionPending ? gm_cb_submission_group_locked(cb) : nil;
    pthread_mutex_unlock(&cb->_q->_commitMu);
    if (group) dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
}

static BOOL gm_cb_compute_display_pipe_sync(RDNA4CommandBuffer *cb, BOOL checkPreparedSlots) {
    (void)checkPreparedSlots;
    const BOOL ws = rdna4_is_ws();
    if (!ws || !cb) return NO;
    BOOL hasNonIoAccelDisp = NO;
    for (RDNA4Texture *t in cb->_iow) {
        RDNA4Texture *root = t;
        while (root && root->_parentTex) root = root->_parentTex;
        if (!root || root->_ioAccelSharedVram || ![root rdna4IsDisp]) continue;
        hasNonIoAccelDisp = YES;
        break;
    }
    return gm_cb_needs_display_pipe_sync(ws ? true : false, hasNonIoAccelDisp ? true : false) ? YES : NO;
}

/* A failed commit still retires, off the committing thread, so completion handlers run. While the
 * device is healthy it takes the queue's last submitted timeline point, like an empty command
 * buffer, and so completes behind the buffers committed before it. */
- (void)rdna4RetireFailedCommit GM_OBJC_DIRECT {
    RDNA4CommandQueue *queue = _q;
    uint64_t point = 0ull;
    BOOL compute = NO;
    if (queue) pthread_mutex_lock(&queue->_commitMu);
    if (queue && RDNA4R.ok && !gm_vk_is_quarantined(&RDNA4R.coreDev)) {
        compute = [queue rdna4OrderLastWasCompute];
        point = atomic_load_explicit(compute ? &queue->_sched.compute_signal_seq
                                             : &queue->_sched.gfx_signal_seq, memory_order_acquire);
    }
    if (point != 0ull) {
        _core.signal_val = point;
        _core.uses_compute_queue = compute;
        [queue rdna4EnqueueTimelineRetire:self signalVal:point isCompute:compute];
    } else {
        dispatch_queue_t retireQ = gm_cb_retire_dispatch_queue();
        dispatch_async(retireQ, ^{ [self rdna4RetireCompletedOnQueue:retireQ]; });
    }
    if (queue) {
        gm_cb_submitted_locked(self);
        pthread_mutex_unlock(&queue->_commitMu);
    }
}

- (BOOL)rdna4Finish:(NSError **)err {
    if (RDNA4R.ok && (RDNA4R.coreDev.bar.full_bar || RDNA4R.coreDev.bar.shared_vram_mode != GM_SHARED_VRAM_FORCE_OFF)) gm_wc_sfence();
    RDNA4CommandQueue *queue = _q;
    dispatch_group_t prior = nil;
    pthread_mutex_lock(&_retireMu);
    if (_committed) {
        pthread_mutex_unlock(&_retireMu);
        return _encErr == nil;
    }
    BOOL segmented = queue && RDNA4R.ok && _eventSegments.count;
    if (queue) {
        if (segmented) {
            _submissionOrder = dispatch_group_create();
            dispatch_group_enter(_submissionOrder);
            gm_cmd_sched_event_segments_begin(&queue->_sched);
            _eventSegmentsTracked = YES;
        }
        pthread_mutex_lock(&queue->_commitMu);
        if (_enqueueReserved) {
            prior = gm_cb_still_pending(_enqueuePrior);
            _enqueuePrior = nil;
        } else {
            prior = gm_cb_queue_tail_locked(queue);
            queue->_enqueueTailGate = nil;
            queue->_lastOrderedCommit = self;
        }
        _submissionPending = true;
        pthread_mutex_unlock(&queue->_commitMu);
    }
    BOOL hasPendingFenceWait = NO;
    if (queue && RDNA4R.ok && !segmented && _fenceWaits.count > 0u) {
        for (RDNA4FenceCheckpoint *cp in _fenceWaits) {
            if (![cp rdna4IsSubmittedOrComplete]) {
                hasPendingFenceWait = YES;
                break;
            }
        }
    }
    BOOL deferred = segmented || prior != nil || hasPendingFenceWait;
    if (deferred) {
        _retireDoneSem = dispatch_semaphore_create(0);
        _asyncCommitted = YES;
    }
    if (_core.status < GM_CB_STATUS_COMMITTED) _core.status = GM_CB_STATUS_COMMITTED;
    _kernelStart = (double)rdna4_now() * 1e-9;
    _committed = YES;
    pthread_mutex_unlock(&_retireMu);
    if (segmented && !_encErr && rdna4_shared_event_timeline_enabled() && RDNA4R.timelineSync.capable) {
        [self rdna4RecordCommittedSharedSignals];
    }
    if (deferred) {
        atomic_store_explicit(&_needsDisplayPipeSync,
                              gm_cb_compute_display_pipe_sync(self, NO) ? true : false,
                              memory_order_release);
        dispatch_block_t submit = ^{
            if (![self rdna4SubmitCommitted:NULL]) [self rdna4RetireFailedCommit];
        };
        dispatch_queue_t executor = gm_cb_submit_qos_queue();
        if (prior) dispatch_group_notify(prior, executor, submit);
        else dispatch_async(executor, submit);
        return YES;
    }
    BOOL submitted = [self rdna4SubmitCommitted:err];
    if (!submitted) [self rdna4RetireFailedCommit];
    return submitted;
}

- (BOOL)rdna4SubmitCommitted:(NSError **)err GM_OBJC_DIRECT {
    if (rdna4_is_ws()) {
        rdna4_vs_note_submit();
    } else {
        gm_cb_frame_pacing_ensure_init();
        gm_cb_apply_game_mode_if_active();
        if (_presentDrawables.count > 0u) gm_cb_pace_present_if_active();
    }

    if (_scheduleAfterPublish && _eventDirty.count && _vk == VK_NULL_HANDLE)
        (void)[self rdna4EnsureRecording];
    [self rdna4FlushEventWrites:_vk];
    if (_encErr) {
        if (_eventSegments.count) [self rdna4FailAllEventSegmentSignalsFrom:0];
        rdna4_event_fail_signals(_pendingEventSignals);
        gm_cb_signal_available(self);
        if (err) *err = _encErr;
        return NO;
    }
    if (_eventSegments.count == 0u && _pendingEventWaits.count && ![self rdna4AwaitEventList:_pendingEventWaits]) {
        rdna4_event_fail_signals(_pendingEventSignals);
        gm_cb_signal_available(self);
        if (err) *err = _encErr;
        return NO;
    }
    if (_eventSegments.count == 0u && _fenceWaits.count > 0u && !gm_cb_await_fence_waits(self, _fenceWaits)) {
        rdna4_event_fail_signals(_pendingEventSignals);
        gm_cb_signal_available(self);
        if (err) *err = _encErr;
        return NO;
    }
    /* Worst-case writeback set for commit-time dedupe is bounded by _iow count. */
    NSUInteger wbCount = _iow.count;
    uint64_t *wbKeys = NULL;
    uint8_t *wbSkip = NULL;
    uint64_t wbKeysStack[64];
    uint8_t wbSkipStack[64];
    if (wbCount > 0u && wbCount <= 64u) {
        wbKeys = wbKeysStack;
        wbSkip = wbSkipStack;
    } else if (wbCount > 64u) {
        wbKeys = (uint64_t *)calloc(wbCount, sizeof(uint64_t));
        wbSkip = (uint8_t *)calloc(wbCount, sizeof(uint8_t));
        if (!wbKeys || !wbSkip) { free(wbKeys); free(wbSkip); wbKeys = NULL; wbSkip = NULL; wbCount = 0u; }
    }
    if (wbKeys && wbSkip) {
        NSUInteger wi = 0u;
        for (RDNA4Texture *t in _iow) {
            RDNA4Texture *root = t;
            while (root && root->_parentTex) root = root->_parentTex;
            if (root && root->_ios && root->_iosId != 0u &&
                !root->_ioAccelSharedVram && !root->_vsOwned && !root->_iosLinear) {
                wbKeys[wi] = gm_ios_plane_alias_key(root->_iosId, (uint32_t)root->_iosPlane);
            } else {
                wbKeys[wi] = 0ull;
            }
            wi++;
        }
        for (NSUInteger i = 0u; i < wi; ++i) {
            if (wbKeys[i] != 0ull && !gm_ios_writeback_dedupe_last_wins(wbKeys, wi, i)) wbSkip[i] = 1u;
        }
    }
    NSUInteger wbi = 0u;
    for (RDNA4Texture *t in _iow) {
        const NSUInteger wbIdx = wbi++;
        if (wbSkip && wbIdx < wbCount && wbSkip[wbIdx]) continue;
        RDNA4Texture *root = t;
        while (root && root->_parentTex) root = root->_parentTex;
        if ([_eventFlushed containsObject:t] || (root && [_eventFlushed containsObject:root])) continue;
        if (root && root->_ioAccelSharedVram) continue;
        if (root && root->_vsOwned) {
            if (root->_vsId && root->_ios) {
                rdna4_vs_note_write_seed(root->_vsId, IOSurfaceGetSeed(root->_ios));
            }
            continue;
        }
        if (![self rdna4RecordWriteback:t command:_vk forceSync:[t rdna4IsIOS]]) {
            [self rdna4Fail:rdna4_err(51, @"texture writeback recording failed")];
        }
    }
    if (wbKeys && wbKeys != wbKeysStack) free(wbKeys);
    if (wbSkip && wbSkip != wbSkipStack) free(wbSkip);
    if (_encErr) {
        if (_eventSegments.count) [self rdna4FailAllEventSegmentSignalsFrom:0];
        rdna4_event_fail_signals(_pendingEventSignals);
        gm_cb_signal_available(self);
        if (err) *err = _encErr;
        return NO;
    }
    [self rdna4StampCommittedWritebackGens];

    if (_q && RDNA4R.ok) {
        const BOOL useCompQ = (_core.uses_compute_queue && _eventSegments.count == 0u && !_segQueue.has_pm4) ? YES : NO;

        /* Encode pending argument summary owners into the active recording before closing _vk. */
        if (_argumentIntents.count > 0u && _recording && !_ended && _vk != VK_NULL_HANDLE) {
            NSError *sumErr = nil;
            NSArray *attempts = nil;
            rdna4_full_barrier(_vk);
            if (!rdna4_argument_summary_owners_encode(_argumentIntents, _vk, &attempts, &sumErr)) {
                [self rdna4Fail:sumErr ?: rdna4_err(52, @"argument summary encoding failed")];
                if (_eventSegments.count) [self rdna4FailAllEventSegmentSignalsFrom:0];
                rdna4_event_fail_signals(_pendingEventSignals);
                gm_cb_signal_available(self);
                if (err) *err = _encErr;
                return NO;
            }
            if (attempts.count) [_argumentSummaryAttempts addObjectsFromArray:attempts];
            rdna4_host_visibility_barrier(_vk);
        }

        /* Lazy PREINITIALIZED -> GENERAL linear-image preamble CB submitted together with
         * [managed_init, linear_init, vk] in a single vkQueueSubmit. Record BEFORE acquiring
         * managedMgr.submit_mu so any failure here never touches or drains Managed dirty state,
         * and defer texture layout commitment to rdna4LinearDidSubmit after GPU submission. */
        if ([self rdna4NeedsMetal4LinearInit]) {
            VkCommandPool linPool = VK_NULL_HANDLE;
            VkCommandBuffer linCmd = [_q rdna4AllocCmdFromPool:&linPool compute:useCompQ];
            if (linCmd == VK_NULL_HANDLE) {
                [self rdna4Fail:rdna4_err(52, @"failed to allocate linear init command buffer")];
                if (_eventSegments.count) [self rdna4FailAllEventSegmentSignalsFrom:0];
                rdna4_event_fail_signals(_pendingEventSignals);
                gm_cb_signal_available(self);
                if (err) *err = _encErr;
                return NO;
            }
            VkCommandBufferBeginInfo bi = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            };
            VkResult linBegin = VK_SUCCESS;
            if (RDNA4R.coreDev.vk.begin_command_buffer) {
                linBegin = RDNA4R.coreDev.vk.begin_command_buffer(linCmd, &bi);
            }
            if (linBegin != VK_SUCCESS) {
                [_q rdna4FreeCmd:linCmd pool:linPool];
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkBeginCommandBuffer(linear init) failed: %d", linBegin])];
                if (_eventSegments.count) [self rdna4FailAllEventSegmentSignalsFrom:0];
                rdna4_event_fail_signals(_pendingEventSignals);
                gm_cb_signal_available(self);
                if (err) *err = _encErr;
                return NO;
            }
            BOOL rec = gm_cb_record_linear_init(linCmd, _linearInitTextures, useCompQ, nil);
            VkResult linEnd = VK_SUCCESS;
            if (RDNA4R.coreDev.vk.end_command_buffer) {
                linEnd = RDNA4R.coreDev.vk.end_command_buffer(linCmd);
            }
            if (linEnd != VK_SUCCESS) {
                [_q rdna4FreeCmd:linCmd pool:linPool];
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer(linear init) failed: %d", linEnd])];
                if (_eventSegments.count) [self rdna4FailAllEventSegmentSignalsFrom:0];
                rdna4_event_fail_signals(_pendingEventSignals);
                gm_cb_signal_available(self);
                if (err) *err = _encErr;
                return NO;
            }
            if (rec) {
                _linearInitVk = linCmd;
                _linearInitPool = linPool;
                _core.linear_init_cmd = linCmd;
            } else {
                [_q rdna4FreeCmd:linCmd pool:linPool];
            }
        }

        /* Dedicated upload command buffer when any dual-copy Managed buffer has dirty ranges,
         * allocated on the same queue family as _vk so [managed_init, linear_init, vk] submit together.
         * Hold managedMgr.submit_mu from dirty drain through vkQueueSubmit (or rollback on failure)
         * so no concurrent CB on another queue can observe any_dirty_count==0 and overtake an
         * unsubmitted upload or miss rolled-back dirty ranges. */
        BOOL heldManagedSubmitMu = NO;
        gm_managed_upload_rollback_t upRb;
        gm_managed_upload_rollback_init(&upRb);
        if (atomic_load_explicit(&RDNA4R.managedMgr.any_dirty_count, memory_order_acquire) > 0u) {
            VkCommandPool upPool = VK_NULL_HANDLE;
            VkCommandBuffer upCmd = [_q rdna4AllocCmdFromPool:&upPool compute:useCompQ];
            if (upCmd == VK_NULL_HANDLE) {
                if (_linearInitVk != VK_NULL_HANDLE) {
                    [_q rdna4FreeCmd:_linearInitVk pool:_linearInitPool];
                    _linearInitVk = VK_NULL_HANDLE;
                    _linearInitPool = VK_NULL_HANDLE;
                    _core.linear_init_cmd = VK_NULL_HANDLE;
                }
                [self rdna4Fail:rdna4_err(52, @"failed to allocate managed upload command buffer")];
                if (_eventSegments.count) [self rdna4FailAllEventSegmentSignalsFrom:0];
                rdna4_event_fail_signals(_pendingEventSignals);
                gm_cb_signal_available(self);
                if (err) *err = _encErr;
                return NO;
            }
            atomic_fetch_add_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
            pthread_mutex_lock(&RDNA4R.managedMgr.submit_mu);
            heldManagedSubmitMu = YES;
            VkCommandBufferBeginInfo bi = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            };
            VkResult upBegin = VK_SUCCESS;
            if (RDNA4R.coreDev.vk.begin_command_buffer) {
                upBegin = RDNA4R.coreDev.vk.begin_command_buffer(upCmd, &bi);
            }
            if (upBegin != VK_SUCCESS) {
                pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                heldManagedSubmitMu = NO;
                [_q rdna4FreeCmd:upCmd pool:upPool];
                if (_linearInitVk != VK_NULL_HANDLE) {
                    [_q rdna4FreeCmd:_linearInitVk pool:_linearInitPool];
                    _linearInitVk = VK_NULL_HANDLE;
                    _linearInitPool = VK_NULL_HANDLE;
                    _core.linear_init_cmd = VK_NULL_HANDLE;
                }
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkBeginCommandBuffer(managed upload) failed: %d", upBegin])];
                if (_eventSegments.count) [self rdna4FailAllEventSegmentSignalsFrom:0];
                rdna4_event_fail_signals(_pendingEventSignals);
                gm_cb_signal_available(self);
                if (err) *err = _encErr;
                return NO;
            }
            uint32_t nup = gm_cmd_sched_prepare_managed_uploads_rb(&_q->_sched, &_core, upCmd, &upRb);
            VkResult upEnd = VK_SUCCESS;
            if (RDNA4R.coreDev.vk.end_command_buffer) {
                upEnd = RDNA4R.coreDev.vk.end_command_buffer(upCmd);
            }
            if (upEnd != VK_SUCCESS) {
                (void)gm_cmd_sched_rollback_managed_uploads(&_q->_sched, &_core, &upRb);
                pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                heldManagedSubmitMu = NO;
                [_q rdna4FreeCmd:upCmd pool:upPool];
                if (_linearInitVk != VK_NULL_HANDLE) {
                    [_q rdna4FreeCmd:_linearInitVk pool:_linearInitPool];
                    _linearInitVk = VK_NULL_HANDLE;
                    _linearInitPool = VK_NULL_HANDLE;
                    _core.linear_init_cmd = VK_NULL_HANDLE;
                }
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer(managed upload) failed: %d", upEnd])];
                if (_eventSegments.count) [self rdna4FailAllEventSegmentSignalsFrom:0];
                rdna4_event_fail_signals(_pendingEventSignals);
                gm_cb_signal_available(self);
                if (err) *err = _encErr;
                return NO;
            }
            if (nup > 0u) {
                _uploadVk = upCmd;
                _uploadPool = upPool;
            } else {
                gm_managed_upload_rollback_destroy(&upRb);
                pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                heldManagedSubmitMu = NO;
                [_q rdna4FreeCmd:upCmd pool:upPool];
            }
        }

        if (_eventSegments.count > 0u) {
            if (_uploadVk != VK_NULL_HANDLE) {
                /* Complete Managed upload BEFORE releasing submit_mu so no concurrent CB on
                 * another queue can observe any_dirty_count==0 ahead of this upload. */
                BOOL upComp = (_uploadPool == (_q ? _q->_compPool : VK_NULL_HANDLE) && _uploadPool != VK_NULL_HANDLE);
                BOOL upOk = [self rdna4SubmitAndWaitSingleCmd:_uploadVk isCompute:upComp];
                if (!_gpuRetireUnresolved) {
                    [_q rdna4FreeCmd:_uploadVk pool:_uploadPool];
                    _uploadVk = VK_NULL_HANDLE;
                    _uploadPool = VK_NULL_HANDLE;
                    _core.managed_init_cmd = VK_NULL_HANDLE;
                }
                if (!upOk) {
                    if (!_gpuRetireUnresolved) {
                        (void)gm_cmd_sched_rollback_managed_uploads(&_q->_sched, &_core, &upRb);
                    } else {
                        gm_managed_upload_rollback_destroy(&upRb);
                    }
                    if (heldManagedSubmitMu) {
                        pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                        atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                        heldManagedSubmitMu = NO;
                    }
                    [self rdna4Fail:rdna4_err(52, @"managed upload submit failed for event CB")];
                    [self rdna4FailAllEventSegmentSignalsFrom:0];
                    gm_cb_signal_available(self);
                    if (err) *err = _encErr;
                    return NO;
                }
            }
            gm_managed_upload_rollback_destroy(&upRb);
            if (heldManagedSubmitMu) {
                pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                heldManagedSubmitMu = NO;
            }
            if (![self rdna4SealCurrentEventSegment]) {
                [self rdna4CancelDispSlots];
                [self rdna4FailAllEventSegmentSignalsFrom:0];
                gm_cb_signal_available(self);
                if (err) *err = _encErr;
                return NO;
            }
            _ended = YES;
            _kernelEnd = (double)rdna4_now() * 1e-9;
            if (_kernelEnd < _kernelStart) _kernelEnd = _kernelStart;
            _gpuStart = (_kernelEnd > 0.0) ? _kernelEnd : 1e-6;
            const BOOL deferSchedForIoAccel = gm_cb_event_defer_scheduled_for_ioaccel(
                _scheduleAfterPublish ? true : false,
                _ioAccelWrittenTextures.count > 0u) ? YES : NO;
            NSArray *schedH = nil;
            dispatch_semaphore_t schedSem = nil;
            if (!_scheduleAfterPublish && !deferSchedForIoAccel) {
                pthread_mutex_lock(&_retireMu);
                if (!_encErr && atomic_load_explicit(&_core.status, memory_order_acquire) < GM_CB_STATUS_SCHEDULED) {
                    atomic_store_explicit(&_core.status, GM_CB_STATUS_SCHEDULED, memory_order_release);
                }
                if (_scheduledHandlers.count > 0u) {
                    schedH = [_scheduledHandlers copy];
                    [_scheduledHandlers removeAllObjects];
                    schedSem = dispatch_semaphore_create(0);
                    _schedDoneSem = schedSem;
                }
                pthread_mutex_unlock(&_retireMu);
            }
            pthread_mutex_lock(&_q->_commitMu);
            [self rdna4ChainIOSurfaceHandoff];
            if (!deferSchedForIoAccel) gm_cb_submitted_locked(self);
            pthread_mutex_unlock(&_q->_commitMu);
            if (schedH.count) {
                dispatch_async(gm_cb_submit_qos_queue(), ^{
                    pthread_mutex_lock(&self->_retireMu);
                    self->_schedThread = pthread_self();
                    pthread_mutex_unlock(&self->_retireMu);
                    for (MTLCommandBufferHandler h in schedH) h((id<MTLCommandBuffer>)self);
                    pthread_mutex_lock(&self->_retireMu);
                    self->_schedThread = NULL;
                    pthread_mutex_unlock(&self->_retireMu);
                    dispatch_semaphore_signal(schedSem);
                });
            }
            [self rdna4ExecuteEventSegmentsAsync];
            return YES;
        }

        if (_segQueue.has_pm4) {
            /* Mixed or pure-PM4 CB: execute RADV uploads, linear-init preamble, pre-PM4 RADV segments,
             * PM4 IBs, and post-PM4 RADV segments strictly in recorded Metal encoder order at commit time.
             * When kernel timeline syncobj export is available, chain RADV <-> PM4 on GPU with 0 CPU waits. */
            const BOOL useGpuTl =
                gm_cmd_sched_has_gpu_timeline_bridge(&_q->_sched) &&
                (RDNA4R.hotpathRouter.submit_ops.submit_ib_timeline_fn != NULL);
            gm_cb_radv_seg_ctx_t segCtx = {
                .cb = self,
                .sched = &_q->_sched,
                .activeFence = VK_NULL_HANDLE,
            };
            if (useGpuTl) {
                /* Prepend in reverse order so execution runs: _uploadVk -> _linearInitVk -> segments. */
                if (_linearInitVk != VK_NULL_HANDLE) {
                    if (!gm_cb_seg_prepend_radv(&_segQueue, _linearInitVk)) {
                        (void)gm_cmd_sched_rollback_managed_uploads(&_q->_sched, &_core, &upRb);
                        if (heldManagedSubmitMu) {
                            pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                            atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                        }
                        [self rdna4Fail:rdna4_err(52, @"failed to enqueue linear init before PM4")];
                        rdna4_event_fail_signals(_pendingEventSignals);
                        if (err) *err = _encErr;
                        return NO;
                    }
                }
                if (_uploadVk != VK_NULL_HANDLE) {
                    if (!gm_cb_seg_prepend_radv(&_segQueue, _uploadVk)) {
                        (void)gm_cmd_sched_rollback_managed_uploads(&_q->_sched, &_core, &upRb);
                        if (heldManagedSubmitMu) {
                            pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                            atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                        }
                        [self rdna4Fail:rdna4_err(52, @"failed to enqueue managed upload before PM4")];
                        rdna4_event_fail_signals(_pendingEventSignals);
                        if (err) *err = _encErr;
                        return NO;
                    }
                }
            } else {
                if (_uploadVk != VK_NULL_HANDLE) {
                    uint64_t upTok = 0ull;
                    if (gm_cb_submit_radv_seg(&segCtx, _uploadVk, &upTok) != 0 ||
                        gm_cb_wait_radv_seg(&segCtx, upTok) != 0) {
                        if (!_gpuRetireUnresolved) {
                            (void)gm_cmd_sched_rollback_managed_uploads(&_q->_sched, &_core, &upRb);
                        } else {
                            gm_managed_upload_rollback_destroy(&upRb);
                        }
                        if (heldManagedSubmitMu) {
                            pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                            atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                        }
                        [self rdna4Fail:rdna4_err(52, @"managed upload submit before PM4 failed")];
                        rdna4_event_fail_signals(_pendingEventSignals);
                        if (err) *err = _encErr;
                        return NO;
                    }
                    gm_managed_upload_rollback_destroy(&upRb);
                    if (heldManagedSubmitMu) {
                        pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                        atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                        heldManagedSubmitMu = NO;
                    }
                }
                if (_linearInitVk != VK_NULL_HANDLE) {
                    uint64_t linTok = 0ull;
                    if (gm_cb_submit_radv_seg(&segCtx, _linearInitVk, &linTok) != 0 ||
                        gm_cb_wait_radv_seg(&segCtx, linTok) != 0) {
                        gm_managed_upload_rollback_destroy(&upRb);
                        if (heldManagedSubmitMu) {
                            pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                            atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                        }
                        [self rdna4Fail:rdna4_err(52, @"linear init submit before PM4 failed")];
                        rdna4_event_fail_signals(_pendingEventSignals);
                        if (err) *err = _encErr;
                        return NO;
                    }
                    for (RDNA4Texture *t in _linearInitTextures) [t rdna4LinearDidSubmit];
                }
            }
            if (_recording && !_ended && _vk != VK_NULL_HANDLE) {
                [self rdna4PrepareDispScanoutForCmd:_vk];
                if (RDNA4R.coreDev.vk.end_command_buffer) {
                    VkResult er = RDNA4R.coreDev.vk.end_command_buffer(_vk);
                    if (er != VK_SUCCESS) {
                        (void)gm_cmd_sched_rollback_managed_uploads(&_q->_sched, &_core, &upRb);
                        if (heldManagedSubmitMu) {
                            pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                            atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                        }
                        [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer failed: %d", er])];
                        rdna4_event_fail_signals(_pendingEventSignals);
                        if (err) *err = _encErr;
                        return NO;
                    }
                }
                if (!gm_cb_seg_push_radv(&_segQueue, _vk)) {
                    (void)gm_cmd_sched_rollback_managed_uploads(&_q->_sched, &_core, &upRb);
                    if (heldManagedSubmitMu) {
                        pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                        atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                    }
                    [self rdna4Fail:rdna4_err(52, @"failed to enqueue trailing RADV segment")];
                    rdna4_event_fail_signals(_pendingEventSignals);
                    gm_cb_signal_available(self);
                    if (err) *err = _encErr;
                    return NO;
                }
                [_extraSegCmds addObject:[NSValue valueWithPointer:(void *)(uintptr_t)_vk]];
                [_extraSegPools addObject:[NSValue valueWithPointer:(void *)(uintptr_t)_pool]];
                _vk = VK_NULL_HANDLE;
                _pool = VK_NULL_HANDLE;
                _core.vk_cmd = VK_NULL_HANDLE;
                _recording = NO;
                _ended = YES;
            }
            const BOOL hadWaitOrDefer =
                (_asyncCommitted || _pendingEventWaits.count > 0u || _fenceWaits.count > 0u) ? YES : NO;
            if (_ioAccelReadTextures.count > 0u) {
                [self rdna4ResyncIOAccelSharedTexturesBeforeSubmit:hadWaitOrDefer];
            }
            if (_ioAccelWrittenTextures.count > 0u) {
                [self rdna4FenceIOAccelWriteTargetsBeforeSubmit];
            }
            if (_core.ext_wait_count > 0u && RDNA4R.coreDev.vk.wait_semaphores) {
                VkSemaphoreWaitInfo ewi = {
                    .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                    .semaphoreCount = _core.ext_wait_count,
                    .pSemaphores = _core.ext_wait_sems,
                    .pValues = _core.ext_wait_vals,
                };
                const uint64_t waitNs = rdna4_is_ws() ? UINT64_C(5000000000) : UINT64_C(30000000000);
                VkResult ewr = RDNA4R.coreDev.vk.wait_semaphores(RDNA4R.dev, &ewi, waitNs);
                if (ewr == VK_SUCCESS) _core.ext_wait_count = 0u;
                else if (ewr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(self, ewr);
            }
            VkSemaphore azSem = VK_NULL_HANDLE;
            uint64_t azVal = 0ull;
            uint32_t azKh = 0u;
            BOOL azNeedCpuDrain = NO;
            const BOOL azHasGpuWait = rdna4_mem_zero_get_gpu_wait(&azSem, &azVal, &azKh, &azNeedCpuDrain);
            if (!useGpuTl) {
                if (azHasGpuWait || azNeedCpuDrain) rdna4_mem_zero_drain();
            } else if (!azHasGpuWait && azNeedCpuDrain) {
                rdna4_mem_zero_drain();
            }

            (void)gm_bytes_ring_flush_bar0_if_dirty(&_bytesRing);
            gm_cb_seg_radv_ops_t radvOps;
            memset(&radvOps, 0, sizeof(radvOps));
            radvOps.ctx = &segCtx;
            radvOps.submit_radv_seg_fn = gm_cb_submit_radv_seg;
            radvOps.wait_radv_seg_fn = gm_cb_wait_radv_seg;
            if (useGpuTl) {
                if (azHasGpuWait && azKh != 0u && azSem != VK_NULL_HANDLE && azVal != 0ull) {
                    segCtx.extraWaitSem = azSem;
                    segCtx.extraWaitKhandle = azKh;
                    radvOps.initial_extra_wait_khandle = azKh;
                    radvOps.initial_extra_wait_val = azVal;
                    radvOps.initial_extra_wait_sem = azSem;
                }
                pthread_mutex_lock(&_q->_commitMu);
                radvOps.gfx_tl_khandle = _q->_sched.gfx_tl_khandle;
                radvOps.compute_tl_khandle = _q->_sched.compute_tl_khandle;
                radvOps.initial_gfx_wait_val = atomic_load_explicit(&_q->_sched.gfx_signal_seq, memory_order_acquire);
                radvOps.initial_compute_wait_val = atomic_load_explicit(&_q->_sched.compute_signal_seq, memory_order_acquire);
                radvOps.next_tl_val_fn = gm_cb_next_tl_val;
                radvOps.submit_radv_seg_timeline_fn = gm_cb_submit_radv_seg_timeline;
            }
            if (RDNA4R.coreDev.bar.full_bar || RDNA4R.coreDev.bar.shared_vram_mode != GM_SHARED_VRAM_FORCE_OFF) gm_wc_sfence();
            gm_pm4_status_t qst = gm_cb_seg_queue_execute(
                &_segQueue, &RDNA4R.hotpathRouter, &radvOps, UINT64_C(5000000000));
            if (useGpuTl) {
                if (qst == GM_PM4_OK) {
                    if (_segQueue.last_tl_valid) {
                        [_q rdna4NoteQueueSubmittedCompute:_segQueue.last_tl_is_compute ? YES : NO];
                    }
                    [self rdna4ChainIOSurfaceHandoff];
                }
                pthread_mutex_unlock(&_q->_commitMu);
            }
            if (qst != GM_PM4_OK && !_gpuRetireUnresolved) {
                (void)gm_cmd_sched_rollback_managed_uploads(&_q->_sched, &_core, &upRb);
            } else {
                gm_managed_upload_rollback_destroy(&upRb);
            }
            if (heldManagedSubmitMu) {
                pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                heldManagedSubmitMu = NO;
            }
            _tailRadvFence = segCtx.activeFence;
            if (qst != GM_PM4_OK) {
                if ((_hasIOSWritebacks || _hasIOSUploads) && !_gpuRetireUnresolved) {
                    _gpuRetireUnresolved = YES;
                    rdna4_quarantine(self, VK_ERROR_DEVICE_LOST);
                }
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"ordered PM4/RADV submit failed: %d", (int)qst])];
                rdna4_event_fail_signals(_pendingEventSignals);
                if (err) *err = _encErr;
                return NO;
            }
            if (useGpuTl) {
                for (RDNA4Texture *t in _linearInitTextures) [t rdna4LinearDidSubmit];
            }
            _hasPm4Submit = YES;
            if (_segQueue.used_gpu_timeline && _segQueue.last_tl_valid) {
                _core.signal_val = _segQueue.last_tl_val;
                _core.uses_compute_queue = _segQueue.last_tl_is_compute;
                _pm4ComputeSeq = 0ull;
                _pm4WsSeq = 0ull;
                _pm4WsHwIp = RDNA4N_HW_IP_GFX;
                if (_ioAccelWrittenTextures.count > 0u) {
                    const uint32_t pubKh = _segQueue.last_tl_is_compute
                        ? _q->_sched.compute_tl_khandle : _q->_sched.gfx_tl_khandle;
                    if (pubKh == 0u || _segQueue.last_tl_val == 0ull ||
                        ![self rdna4PublishIOAccelSharedWritesWithSyncobj:pubKh
                                                               fenceValue:_segQueue.last_tl_val]) {
                        _scheduleAfterPublish = YES;
                        _hasNonVsIOSWrite = YES;
                    }
                }
            } else {
                _pm4ComputeSeq = _segQueue.last_pm4_seq[RDNA4N_HW_IP_COMPUTE];
                _pm4WsSeq = _segQueue.last_pm4_seq[RDNA4N_HW_IP_GFX];
                _pm4WsHwIp = RDNA4N_HW_IP_GFX;
                if (_ioAccelWrittenTextures.count > 0u) {
                    _scheduleAfterPublish = YES;
                    _hasNonVsIOSWrite = YES;
                }
            }
            _pser = gm_memory_pool_next_serial(&RDNA4P.core);
            gm_cb_end_encode_tracking(self, NO);
            [self rdna4NoteDispCommit];
            if (_dbRecToken != 0ull) {
                (void)gm_db_commit_recording(&RDNA4R.descBufMgr, _dbRecToken, _pser);
                _dbRecToken = 0ull;
            }
            gm_hotpath_note_submit_serial(&RDNA4R.hotpathRouter, _pser);
            gm_cb_res_sync_commit(&_resSyncList, _pser);
            if (_fenceUpdates.count > 0u && useGpuTl && _segQueue.last_tl_val != 0ull) {
                VkSemaphore pubSem = _segQueue.last_tl_is_compute
                    ? _q->_sched.compute_timeline : _q->_sched.gfx_timeline;
                gm_cb_publish_fence_updates(self, _fenceUpdates, pubSem, _segQueue.last_tl_val);
            }
        } else {
            if (_recording && !_ended && _vk != VK_NULL_HANDLE) {
                [self rdna4PrepareDispScanoutForCmd:_vk];
                if (RDNA4R.coreDev.vk.end_command_buffer) {
                    VkResult er = RDNA4R.coreDev.vk.end_command_buffer(_vk);
                    if (er != VK_SUCCESS) {
                        (void)gm_cmd_sched_rollback_managed_uploads(&_q->_sched, &_core, &upRb);
                        if (heldManagedSubmitMu) {
                            pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                            atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                        }
                        [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"vkEndCommandBuffer failed: %d", er])];
                        rdna4_event_fail_signals(_pendingEventSignals);
                        if (err) *err = _encErr;
                        return NO;
                    }
                }
                _ended = YES;
            }

            /* If another thread drained a Managed dirty range and is submitting its upload CB,
             * wait for it to publish the upload timeline value before sampling wait_managed_val. */
            if (!heldManagedSubmitMu &&
                atomic_load_explicit(&RDNA4R.managedMgr.prep_active, memory_order_acquire) > 0u &&
                (_core.touched_count > 0u || _core.needs_global_managed_drain || _core.uses_indirect_argbuf_or_rt)) {
                pthread_mutex_lock(&RDNA4R.managedMgr.submit_mu);
                pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
            }

            const BOOL isEmptyCmd =
                (_core.managed_init_cmd == VK_NULL_HANDLE &&
                 _core.linear_init_cmd == VK_NULL_HANDLE &&
                 _core.vk_cmd == VK_NULL_HANDLE &&
                 !(_core.has_disp_copy && !_core.disp_copy_superseded && _core.disp_copy_cmd != VK_NULL_HANDLE));

            /* Order async recycled-VRAM zero-fills on RDNA4R.q before MEC compute runs via GPU
             * timeline wait (falling back to CPU drain on wait-slot overflow or missing timeline). */
            if (_core.uses_compute_queue && !isEmptyCmd) {
                VkSemaphore azSem = VK_NULL_HANDLE;
                uint64_t azVal = 0ull;
                BOOL needCpuDrain = NO;
                if (rdna4_mem_zero_get_gpu_wait(&azSem, &azVal, NULL, &needCpuDrain)) {
                    if (!gm_cb_add_ext_timeline_wait(&_core, azSem, azVal,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                            VK_PIPELINE_STAGE_TRANSFER_BIT |
                            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)) {
                        rdna4_mem_zero_drain();
                    }
                } else if (needCpuDrain) {
                    rdna4_mem_zero_drain();
                }
            }

            /* Refresh producer fence & CPU-seed state right before submit for any
             * read-synced ioaccel_vram IOSurfaces (skipping redundant kernel SYNC_SEED
             * on zero-wait immediate submits when IOSurfaceGetSeed is unchanged), and
             * fence write targets (including full-clear targets) against HUBP scanout. */
            if (!isEmptyCmd) {
                const BOOL hadWaitOrDefer =
                    (_asyncCommitted || _pendingEventWaits.count > 0u || _fenceWaits.count > 0u) ? YES : NO;
                if (_ioAccelReadTextures.count > 0u) {
                    [self rdna4ResyncIOAccelSharedTexturesBeforeSubmit:hadWaitOrDefer];
                }
                if (_ioAccelWrittenTextures.count > 0u) {
                    [self rdna4FenceIOAccelWriteTargetsBeforeSubmit];
                }
            }

            (void)gm_bytes_ring_flush_bar0_if_dirty(&_bytesRing);

            /* Serialize cross-queue wait sampling + gm_cmd_sched_submit + timeline FIFO enqueue
             * per RDNA4CommandQueue so Metal FIFO order is preserved across GFX + compute_q. */
            pthread_mutex_lock(&_q->_commitMu);
            if (isEmptyCmd && [_q rdna4OrderLastWasCompute] &&
                atomic_load_explicit(&_q->_sched.compute_signal_seq, memory_order_acquire) > 0ull) {
                _core.uses_compute_queue = true;
            }
            VkResult r = VK_SUCCESS;
            for (;;) {
                if (!_core.uses_compute_queue) {
                    uint64_t compSeq = atomic_load_explicit(&_q->_sched.compute_signal_seq, memory_order_acquire);
                    if (compSeq > _core.wait_compute_val) _core.wait_compute_val = compSeq;
                } else {
                    uint64_t gfxSeq = atomic_load_explicit(&_q->_sched.gfx_signal_seq, memory_order_acquire);
                    if (gfxSeq > _core.wait_gfx_val) _core.wait_gfx_val = gfxSeq;
                }
                r = gm_cmd_sched_submit(&_q->_sched, &_core);
                if (r != VK_NOT_READY) break;
                pthread_mutex_unlock(&_q->_commitMu);
                /* Backpressure: snapshot oldest FIFO entry under sched_mu, wait on OLDEST's
                 * timeline (oldest->uses_compute_queue, NOT self's!), then pop if still head.
                 * Keep heldManagedSubmitMu & prep_active intact until _uploadVk is submitted so
                 * no concurrent CB overtakes drained dirty ranges. */
                uint64_t oldestSig = 0ull;
                bool oldestCompute = false;
                if (gm_cmd_sched_peek_oldest(&_q->_sched, &oldestSig, &oldestCompute)) {
                    [self rdna4WaitTimelineVal:oldestSig onComputeQueue:oldestCompute ? YES : NO];
                    (void)gm_cmd_sched_complete_if_head(&_q->_sched, oldestSig, oldestCompute);
                } else {
                    struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000L };
                    nanosleep(&ts, NULL);
                }
                pthread_mutex_lock(&_q->_commitMu);
            }
            if (r != VK_SUCCESS) {
                pthread_mutex_unlock(&_q->_commitMu);
                (void)gm_cmd_sched_rollback_managed_uploads(&_q->_sched, &_core, &upRb);
                if (heldManagedSubmitMu) {
                    pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                    atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                    heldManagedSubmitMu = NO;
                }
                [self rdna4Fail:rdna4_err(52, [NSString stringWithFormat:@"submit failed: %d", r])];
                if (_core.submit_indeterminate) {
                    /* The GPU may still use this buffer's resources: keep them. */
                    _gpuRetireUnresolved = YES;
                    rdna4_quarantine(self, r);
                }
                [self rdna4FailMetal4FenceUpdates:r];
                rdna4_event_fail_signals(_pendingEventSignals);
                gm_cb_signal_available(self);
                if (err) *err = _encErr;
                return NO;
            }
            gm_managed_upload_rollback_destroy(&upRb);
            if (heldManagedSubmitMu) {
                pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                atomic_fetch_sub_explicit(&RDNA4R.managedMgr.prep_active, 1u, memory_order_acq_rel);
                heldManagedSubmitMu = NO;
            }
            for (RDNA4Texture *t in _linearInitTextures) [t rdna4LinearDidSubmit];
            [_q rdna4NoteQueueSubmittedCompute:_core.uses_compute_queue ? YES : NO];
            _pser = _core.submit_serial;
            gm_cb_end_encode_tracking(self, NO);
            [self rdna4NoteDispCommit];
            for (id intent in _argumentIntents) rdna4_argument_sampler_submit(intent, _pser);
            if (_dbRecToken != 0ull) {
                (void)gm_db_commit_recording(&RDNA4R.descBufMgr, _dbRecToken, _pser);
                _dbRecToken = 0ull;
            }
            gm_hotpath_note_submit_serial(&RDNA4R.hotpathRouter, _pser);
            gm_cb_res_sync_commit(&_resSyncList, _pser);
            if (_fenceUpdates.count > 0u && _core.signal_val != 0ull) {
                VkSemaphore pubSem = _core.uses_compute_queue
                    ? _q->_sched.compute_timeline : _q->_sched.gfx_timeline;
                gm_cb_publish_fence_updates(self, _fenceUpdates, pubSem, _core.signal_val);
            }

            _kernelEnd = (double)rdna4_now() * 1e-9;
            if (_kernelEnd < _kernelStart) _kernelEnd = _kernelStart;
            _gpuStart = (_kernelEnd > 0.0) ? _kernelEnd : 1e-6;

            if (_ioAccelWrittenTextures.count > 0u) {
                const uint32_t pubKh = _core.uses_compute_queue
                    ? _q->_sched.compute_tl_khandle : _q->_sched.gfx_tl_khandle;
                const uint64_t pubVal = _core.signal_val;
                /* Release _commitMu across the kernel PUBLISH_WRITE ioctl (gResRegLock +
                 * IOAccelResource2::dirtyLevel). _submissionPending stays true so subsequent
                 * CBs on _q remain ordered behind this CB before timeline retire enqueue. */
                pthread_mutex_unlock(&_q->_commitMu);
                if (pubKh == 0u || pubVal == 0ull ||
                    ![self rdna4PublishIOAccelSharedWritesWithSyncobj:pubKh fenceValue:pubVal]) {
                    /* Fail closed: fall back to completion-gated publish if timeline publish fails. */
                    _scheduleAfterPublish = YES;
                    _hasNonVsIOSWrite = YES;
                }
                pthread_mutex_lock(&_q->_commitMu);
            }

            NSArray *schedH = nil;
            dispatch_semaphore_t schedSem = nil;
            if (!_scheduleAfterPublish && _scheduledHandlers.count > 0u) {
                schedH = [_scheduledHandlers copy];
                [_scheduledHandlers removeAllObjects];
                schedSem = dispatch_semaphore_create(0);
                _schedDoneSem = schedSem;
            }
            [self rdna4ChainIOSurfaceHandoff];
            if (_core.signal_val != 0ull) {
                [_q rdna4EnqueueTimelineRetire:self signalVal:_core.signal_val
                                     isCompute:_core.uses_compute_queue ? YES : NO];
                gm_cb_submitted_locked(self);
                pthread_mutex_unlock(&_q->_commitMu);
            } else {
                gm_cb_submitted_locked(self);
                pthread_mutex_unlock(&_q->_commitMu);
                dispatch_queue_t retireQ = gm_cb_retire_dispatch_queue();
                dispatch_async(retireQ, ^{
                    [self rdna4RetireCompletedOnQueue:retireQ];
                });
            }
            if (schedH) {
                pthread_mutex_lock(&_retireMu);
                _schedThread = pthread_self();
                pthread_mutex_unlock(&_retireMu);
                for (MTLCommandBufferHandler h in schedH) h((id<MTLCommandBuffer>)self);
                pthread_mutex_lock(&_retireMu);
                _schedThread = NULL;
                pthread_mutex_unlock(&_retireMu);
                dispatch_semaphore_signal(schedSem);
            }
            return YES;
        }
    }

    if (!_hasPm4Submit && _core.ext_wait_count > 0u && ![self rdna4DrainExtWaitsCpu]) {
        [self rdna4Fail:rdna4_err(52, @"external timeline wait on empty command buffer failed")];
        rdna4_event_fail_signals(_pendingEventSignals);
        gm_cb_signal_available(self);
        if (err) *err = _encErr;
        return NO;
    }

    _kernelEnd = (double)rdna4_now() * 1e-9;
    if (_kernelEnd < _kernelStart) _kernelEnd = _kernelStart;
    _gpuStart = (_kernelEnd > 0.0) ? _kernelEnd : 1e-6;

    /* Chain any pending IOSurface handoff BEFORE gm_cb_submitted so a concurrent
     * waitUntilCompleted cannot bypass _priorIOSurfaceHandoff on an empty presentDrawable CB. */
    if (_q) {
        pthread_mutex_lock(&_q->_commitMu);
        if (!_iosHandoff && !_priorIOSurfaceHandoff) [self rdna4ChainIOSurfaceHandoff];
        pthread_mutex_unlock(&_q->_commitMu);
    }

    if (!_scheduleAfterPublish) {
        NSArray *schedH = nil;
        dispatch_semaphore_t schedSem = nil;
        pthread_mutex_lock(&_retireMu);
        if (!_encErr && atomic_load_explicit(&_core.status, memory_order_acquire) < GM_CB_STATUS_SCHEDULED) {
            atomic_store_explicit(&_core.status, GM_CB_STATUS_SCHEDULED, memory_order_release);
        }
        if (_scheduledHandlers.count > 0u) {
            schedH = [_scheduledHandlers copy];
            [_scheduledHandlers removeAllObjects];
            schedSem = dispatch_semaphore_create(0);
            _schedDoneSem = schedSem;
        }
        pthread_mutex_unlock(&_retireMu);
        gm_cb_submitted(self);
        if (schedH.count) {
            pthread_mutex_lock(&_retireMu);
            _schedThread = pthread_self();
            pthread_mutex_unlock(&_retireMu);
            for (MTLCommandBufferHandler h in schedH) h((id<MTLCommandBuffer>)self);
            pthread_mutex_lock(&_retireMu);
            _schedThread = NULL;
            pthread_mutex_unlock(&_retireMu);
            dispatch_semaphore_signal(schedSem);
        }
    }

    /* Fall back to direct async retirement for PM4 or non-timeline queues. */
    dispatch_queue_t retireQ = gm_cb_retire_dispatch_queue();
    if (_q) {
        pthread_mutex_lock(&_q->_commitMu);
        if (_scheduleAfterPublish) gm_cb_submitted_locked(self);
    }
    dispatch_async(retireQ, ^{
        [self rdna4RetireCompletedOnQueue:retireQ];
    });
    if (_q) pthread_mutex_unlock(&_q->_commitMu);
    return YES;
}

- (void)rdna4SetTimelineRetireResult:(int)result GM_OBJC_DIRECT {
    if (result > 0) result = 1;
    else if (result < 0) result = -1;
    else return;
    int expected = 0;
    (void)atomic_compare_exchange_strong_explicit(&_timelineRetireResult, &expected, result,
                                                  memory_order_release, memory_order_relaxed);
}

- (void)rdna4RetireCompletedOnQueue:(dispatch_queue_t)queue {
    if (_priorIOSurfaceHandoff && dispatch_group_wait(_priorIOSurfaceHandoff, DISPATCH_TIME_NOW)) {
        dispatch_group_notify(_priorIOSurfaceHandoff, queue, ^{ [self rdna4RetireCompleted]; });
        return;
    }
    [self rdna4RetireCompleted];
}

- (void)rdna4RetireCompleted {
    pthread_mutex_lock(&_retireMu);
    if (_retiring || _completed) {
        pthread_mutex_unlock(&_retireMu);
        return;
    }
    _retiring = YES;
    _retireThread = pthread_self();
    pthread_mutex_unlock(&_retireMu);
    [self rdna4ReleaseSubmissionOrder];
    [self rdna4ReleaseCommittedSharedSignals];
    if (_priorIOSurfaceHandoff) dispatch_group_wait(_priorIOSurfaceHandoff, DISPATCH_TIME_FOREVER);

    const int timelineResult = atomic_exchange_explicit(&_timelineRetireResult, 0,
                                                        memory_order_acq_rel);
    const BOOL hasSurfaceTransfers = _hasIOSWritebacks || _hasIOSUploads;
    BOOL gpuDone = !hasSurfaceTransfers || (RDNA4R.ok && !gm_vk_is_quarantined(&RDNA4R.coreDev));
    if (timelineResult < 0) {
        gpuDone = NO;
    } else if (_q && RDNA4R.ok && _core.signal_val && gpuDone) {
        gpuDone = (timelineResult > 0)
            ? YES
            : [self rdna4WaitTimelineVal:_core.signal_val onComputeQueue:_core.uses_compute_queue];
    }
    if (_hasPm4Submit && RDNA4R.ok) {
        (void)rdna4_pm4_reclaim_ib_ring_timelines();
    }
    if (_tailRadvFence != VK_NULL_HANDLE && RDNA4R.ok) {
        VkFence tf = _tailRadvFence;
        _tailRadvFence = VK_NULL_HANDLE;
        gm_cb_radv_seg_ctx_t segCtx = { .cb = self };
        if (gm_cb_wait_radv_seg(&segCtx, (uint64_t)(uintptr_t)tf) != 0) gpuDone = NO;
    }
    if (_hasPm4Submit && RDNA4R.hotpathRouter.submit_ops.wait_seq_fn) {
        void *wctx = RDNA4R.hotpathRouter.submit_ops.ctx;
        if (_pm4ComputeSeq) {
            if (RDNA4R.hotpathRouter.submit_ops.wait_seq_fn(
                wctx, RDNA4N_HW_IP_COMPUTE, _pm4ComputeSeq, UINT64_C(5000000000)) != 0) gpuDone = NO;
        }
        if (_pm4WsSeq) {
            if (RDNA4R.hotpathRouter.submit_ops.wait_seq_fn(
                wctx, _pm4WsHwIp, _pm4WsSeq, UINT64_C(5000000000)) != 0) gpuDone = NO;
        }
    }
    if (!gpuDone) {
        if (hasSurfaceTransfers) {
            gm_cb_handle_unresolved_ios_timeout(self, gm_vk_is_quarantined(&RDNA4R.coreDev)
                                                      ? VK_ERROR_DEVICE_LOST : VK_TIMEOUT);
            [self rdna4Fail:rdna4_err(52, @"IOSurface GPU transfer did not retire")];
        } else {
            _gpuRetireUnresolved = YES;
            gm_cb_retain_unresolved(self);
            [self rdna4Fail:rdna4_err(52, @"GPU timeline retirement timed out or failed")];
        }
    }
    pthread_mutex_lock(&_retireMu);
    gm_cb_signal_available(self);

    /* Drain ONLY FIFO entries up to and including &_core under sched_mu. */
    if (_q && RDNA4R.ok && !_gpuRetireUnresolved) {
        (void)gm_cmd_sched_complete_up_to(&_q->_sched, &_core);
    }

    double nowSec = (double)rdna4_now() * 1e-9;
    if (_gpuStart <= 0.0) _gpuStart = (nowSec > 1e-6) ? (nowSec - 1e-6) : 1e-6;
    _gpuEnd = (nowSec > _gpuStart) ? nowSec : (_gpuStart + 1e-6);
    const BOOL needPublish = (_iow.count > 0u && !_iowPublished && !_encErr) ? YES : NO;
    const BOOL forceSyncPub = (_pendingEventSignals.count > 0u || _presentDrawables.count > 0u) ? YES : NO;
    const uint64_t pubCbId = _core.cb_id;
    pthread_mutex_unlock(&_retireMu);

    /* Retire any async-chained segment IOSurface uploads only after GPU completion. */
    if (!_gpuRetireUnresolved && _eventSegments.count > 0u) {
        for (RDNA4CommandSegment *seg in _eventSegments) {
            if (seg->iosUploads) rdna4_ios_retire_uploads(seg);
        }
    }

    if (_ioAccelWrittenTextures.count > 0u && !_ioAccelSharedWritesPublished &&
        !_encErr && !_gpuRetireUnresolved) {
        (void)[self rdna4PublishIOAccelSharedWritesWithSyncobj:0u fenceValue:0ull];
    }

    /* _retiring == YES guarantees single-entry per CB; run heavy IOSurface publish
     * and scanout handoff outside _retireMu so wait/status callers never contend. */
    BOOL didPublish = NO;
    if (needPublish) {
        const BOOL needStagePub = (!_eventSegments.count || _pendingTailIOSWritebackPublish) ? YES : NO;
        if (!needStagePub || gm_cb_publish_iosurface_staging(self, _iosWritebacks, forceSyncPub)) {
            gm_cb_publish_iosurfaces(self, _iow, _iosWritebacks);
            didPublish = YES;
        }
    }
    _pendingTailIOSWritebackPublish = NO;
    rdna4_ios_end_pending_publish(pubCbId);
    /* Unblock any deferred waitUntilScheduled/waitUntilCompleted waiters after publish
     * completes (idempotent if already released at submit/ASYNC_TAIL time). */
    gm_cb_submitted(self);

    pthread_mutex_lock(&_retireMu);
    if (didPublish) _iowPublished = YES;

    /* Apply deferred write-then-sync demotions AFTER this CB's GPU DMA copy has completed. */
    uint64_t doneSer = _pser ? _pser : atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    uint64_t nowNs = rdna4_now();
    if (!_gpuRetireUnresolved) {
        for (RDNA4Buffer *b in _pendingSyncDemote) {
            if (b && b->_hasManaged) {
                (void)gm_managed_note_write_then_sync(&RDNA4R.managedMgr, &b->_managed, doneSer, nowNs);
            }
        }
    }
    [_pendingSyncDemote removeAllObjects];

    for (NSArray *sig in _pendingEventSignals) {
        if (!_encErr && sig.count == 2) rdna4_event_set_value(sig[0], [sig[1] unsignedLongLongValue]);
    }
    if (_encErr) rdna4_event_fail_signals(_pendingEventSignals);
    [_pendingEventSignals removeAllObjects];
    [_pendingEventWaits removeAllObjects];

    NSArray *drawables = _encErr ? nil : [_presentDrawables copy];
    [_presentDrawables removeAllObjects];
    NSArray *internalCompH = _internalCompletedHandlers.count ? [_internalCompletedHandlers copy] : nil;
    [_internalCompletedHandlers removeAllObjects];
    NSArray *schedH = (!_encErr && _scheduledHandlers.count > 0u) ? [_scheduledHandlers copy] : nil;
    [_scheduledHandlers removeAllObjects];
    NSArray *compH = [_completedHandlers copy];
    [_completedHandlers removeAllObjects];
    if (_core.status != GM_CB_STATUS_ERROR) _core.status = GM_CB_STATUS_COMPLETED;
    const BOOL fenceOk = (_encErr == nil && _core.status != GM_CB_STATUS_ERROR);
    gm_cb_complete_fence_updates(_fenceUpdates, fenceOk, (int)VK_ERROR_UNKNOWN);
    NSArray *sumAttempts = _argumentSummaryAttempts.count ? [_argumentSummaryAttempts copy] : nil;
    [_argumentSummaryAttempts removeAllObjects];
    uint64_t pser = _pser;
    pthread_mutex_unlock(&_retireMu);

    if (sumAttempts.count) {
        for (id attempt in sumAttempts) {
            NSError *sumFinishErr = nil;
            (void)rdna4_argument_summary_owners_finish(attempt, fenceOk, pser, &sumFinishErr);
        }
    }

    if (fenceOk) for (void (^ih)(void) in internalCompH) ih();

    for (id entry in drawables) {
        id drawable = entry;
        int presKind = 0;
        double presArg = 0.0;
        if ([entry isKindOfClass:NSArray.class] && [(NSArray *)entry count] >= 3u) {
            NSArray *tup = (NSArray *)entry;
            drawable = tup[0];
            presKind = [tup[1] intValue];
            presArg = [tup[2] doubleValue];
        }
        if (presKind == 1 && [drawable respondsToSelector:@selector(presentAtTime:)]) {
            ((void (*)(id, SEL, CFTimeInterval))objc_msgSend)(drawable, @selector(presentAtTime:), presArg);
        } else if (presKind == 2 && [drawable respondsToSelector:@selector(presentAfterMinimumDuration:)]) {
            ((void (*)(id, SEL, CFTimeInterval))objc_msgSend)(drawable, @selector(presentAfterMinimumDuration:), presArg);
        } else if ([drawable respondsToSelector:@selector(present)]) {
            ((void (*)(id, SEL))objc_msgSend)(drawable, @selector(present));
        }
    }

    /* Release _retained resources and advance completed_serial BEFORE reaping hotpath rings
     * and running user completedHandlers so MPS/heap/PM4 see the updated completed_serial. */
    if (!_gpuRetireUnresolved) [self rdna4PoolDone];
    uint64_t globalDoneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    (void)gm_hotpath_reap_completed_serial(&RDNA4R.hotpathRouter, globalDoneSer);
    pthread_mutex_lock(&_retireMu);
    dispatch_semaphore_t schedSem = _schedDoneSem;
    _schedDoneSem = nil;
    pthread_mutex_unlock(&_retireMu);
    if (schedSem) {
        dispatch_semaphore_wait(schedSem, DISPATCH_TIME_FOREVER);
        dispatch_semaphore_signal(schedSem);
    }
    if (schedH.count) {
        pthread_mutex_lock(&_retireMu);
        _schedThread = pthread_self();
        pthread_mutex_unlock(&_retireMu);
        for (MTLCommandBufferHandler h in schedH) h((id<MTLCommandBuffer>)self);
        pthread_mutex_lock(&_retireMu);
        _schedThread = NULL;
        pthread_mutex_unlock(&_retireMu);
    }
    if (_iosHandoff) dispatch_group_leave(_iosHandoff);
    rdna4_vram_pressure_tick(_gpuRetireUnresolved ? 0ull : pser, rdna4_now(), NO);
    dispatch_queue_t callbacks = _q ? _q->_completionQueue : nil;
    if (callbacks && compH.count) {
        pthread_mutex_lock(&_retireMu);
        _retireThread = NULL;
        pthread_mutex_unlock(&_retireMu);
        dispatch_async(callbacks, ^{
            pthread_mutex_lock(&self->_retireMu);
            self->_retireThread = pthread_self();
            pthread_mutex_unlock(&self->_retireMu);
            [self rdna4CompleteWithHandlers:compH];
        });
    } else {
        [self rdna4CompleteWithHandlers:compH];
    }
}

- (void)rdna4CompleteWithHandlers:(NSArray *)handlers GM_OBJC_DIRECT {
    for (MTLCommandBufferHandler h in handlers) h((id<MTLCommandBuffer>)self);
    pthread_mutex_lock(&_retireMu);
    _completed = YES;
    _retiring = NO;
    pthread_cond_broadcast(&_retireCond);
    pthread_mutex_unlock(&_retireMu);
    if (_retireDoneSem) dispatch_semaphore_signal(_retireDoneSem);
}

- (void)rdna4PoolDone {
    [self rdna4ReleaseIOSurfaceUseCounts];
    uint64_t retireSer = _pser;
    if (_pser) {
        rdna4_fence_close(_pser); _pser = 0;
    }
    gm_cb_end_encode_tracking(self, YES);
    rdna4_mem_zero_poll();
    if (_dbRecToken != 0ull && RDNA4R.ok) {
        gm_db_abort_recording(&RDNA4R.descBufMgr, _dbRecToken);
        _dbRecToken = 0ull;
    }
    if (_committed && !_gpuRetireUnresolved && _hicSyncedGen != 0ull) {
        gm_vk_complete_hic_host_sync(&RDNA4R.coreDev, _hicSyncedCompute ? true : false, _hicSyncedGen);
    }
    _hicSyncedGen = 0ull;
    if (_eventSegmentsTracked) {
        _eventSegmentsTracked = NO;
        if (_q) gm_cmd_sched_event_segments_end(&_q->_sched);
    }
    gm_cb_signal_available(self);
    gm_bytes_ring_retire(&_bytesRing, retireSer);
    if (RDNA4R.ok) {
        const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
        for (NSValue *v in _deferredFbs) {
            VkFramebuffer fb = (VkFramebuffer)(uintptr_t)[v pointerValue];
            if (fb != VK_NULL_HANDLE && vk->destroy_framebuffer) vk->destroy_framebuffer(RDNA4R.dev, fb, NULL);
        }
        [_deferredFbs removeAllObjects];
        for (NSValue *v in _deferredRps) {
            VkRenderPass rp = (VkRenderPass)(uintptr_t)[v pointerValue];
            if (rp != VK_NULL_HANDLE && vk->destroy_render_pass) vk->destroy_render_pass(RDNA4R.dev, rp, NULL);
        }
        [_deferredRps removeAllObjects];
        for (NSValue *v in _deferredQueryPools) {
            VkQueryPool qp = (VkQueryPool)(uintptr_t)[v pointerValue];
            if (qp != VK_NULL_HANDLE && vk->destroy_query_pool) vk->destroy_query_pool(RDNA4R.dev, qp, NULL);
        }
        [_deferredQueryPools removeAllObjects];
        if (_dp != VK_NULL_HANDLE) {
            rdna4_dp_give(_dp);
            _dp = VK_NULL_HANDLE;
        }
        if (_extraDps) {
            for (uint32_t i = 0u; i < _extraDpCount; ++i) {
                if (_extraDps[i] != VK_NULL_HANDLE)
                    rdna4_dp_give(_extraDps[i]);
            }
            free(_extraDps);
            _extraDps = NULL;
            _extraDpCount = 0u;
            _extraDpCap = 0u;
        }
    }
    if (_tailRadvFence != VK_NULL_HANDLE && RDNA4R.ok) {
        rdna4_fence_give(_tailRadvFence);
        _tailRadvFence = VK_NULL_HANDLE;
    }
    if (_eventSegments.count > 0u && _q) {
        for (RDNA4CommandSegment *seg in _eventSegments) {
            seg->hostAction = nil;
            if (seg->_vk != VK_NULL_HANDLE) {
                [_q rdna4FreeCmd:seg->_vk pool:seg->_pool];
                seg->_vk = VK_NULL_HANDLE;
                seg->_pool = VK_NULL_HANDLE;
            }
        }
        [_eventSegments removeAllObjects];
        _curSegment = nil;
    }
    if (_extraSegCmds.count > 0u && _q) {
        NSUInteger n = _extraSegCmds.count;
        for (NSUInteger i = 0u; i < n; ++i) {
            VkCommandBuffer scmd = (VkCommandBuffer)(uintptr_t)[_extraSegCmds[i] pointerValue];
            VkCommandPool spool = (i < _extraSegPools.count)
                ? (VkCommandPool)(uintptr_t)[_extraSegPools[i] pointerValue] : VK_NULL_HANDLE;
            if (scmd != VK_NULL_HANDLE) [_q rdna4FreeCmd:scmd pool:spool];
        }
        [_extraSegCmds removeAllObjects];
        [_extraSegPools removeAllObjects];
    }
    if (_linearInitVk != VK_NULL_HANDLE && _q) {
        [_q rdna4FreeCmd:_linearInitVk pool:_linearInitPool];
        _linearInitVk = VK_NULL_HANDLE;
        _linearInitPool = VK_NULL_HANDLE;
        _core.linear_init_cmd = VK_NULL_HANDLE;
    }
    if (_uploadVk != VK_NULL_HANDLE && _q) {
        [_q rdna4FreeCmd:_uploadVk pool:_uploadPool];
        _uploadVk = VK_NULL_HANDLE;
        _uploadPool = VK_NULL_HANDLE;
    }
    if (_vk != VK_NULL_HANDLE && _q) {
        [_q rdna4FreeCmd:_vk pool:_pool];
        _vk = VK_NULL_HANDLE;
        _pool = VK_NULL_HANDLE;
        _core.vk_cmd = VK_NULL_HANDLE;
    }
    _fxEncoder = nil;
    _logRingBuf = nil;
    _logBufferAddr = 0ull;
    [_linearInitTextures removeAllObjects];
    [_eventDirty removeAllObjects];
    [_eventFlushed removeAllObjects];
    _iosWritebacks = nil;
    _iosPlaneWriters = nil;
    _iosPlaneWriterSeq = nil;
    _iosPlaneReaderSeq = nil;
    [_argumentIntents removeAllObjects];
    [_argumentSummaryAttempts removeAllObjects];
    [self rdna4CancelDispSlots];
    _privateArenaBuf = nil;
    if (_heapRetained.count > 0u) {
        for (id obj in _heapRetained) {
            if ([obj isKindOfClass:RDNA4Buffer.class]) {
                RDNA4Buffer *b = (RDNA4Buffer *)obj;
                if (b->_hpHeap && __atomic_fetch_sub(&b->_hpEncodeRefs, 1u, __ATOMIC_SEQ_CST) == 1u &&
                    __atomic_load_n(&b->_hpAl, __ATOMIC_ACQUIRE)) {
                    uint64_t aid = __atomic_exchange_n(&b->_heapAllocId, 0ull, __ATOMIC_ACQ_REL);
                    if (aid) {
                        const BOOL immediate = ([(RDNA4Heap *)b->_hpHeap type] == MTLHeapTypePlacement) ||
                            (gm_memory_pool_retire_serial(&RDNA4P.core) <=
                             atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire));
                        [(RDNA4Heap *)b->_hpHeap rdna4ReleaseAliasSpan:aid immediateIfIdle:immediate];
                    }
                }
            } else if ([obj isKindOfClass:RDNA4Texture.class]) {
                RDNA4Texture *t = (RDNA4Texture *)obj;
                if (t->_hpHeap && __atomic_fetch_sub(&t->_hpEncodeRefs, 1u, __ATOMIC_SEQ_CST) == 1u &&
                    __atomic_load_n(&t->_hpAl, __ATOMIC_ACQUIRE)) {
                    uint64_t aid = __atomic_exchange_n(&t->_heapAllocId, 0ull, __ATOMIC_ACQ_REL);
                    if (aid) {
                        const BOOL immediate = ([(RDNA4Heap *)t->_hpHeap type] == MTLHeapTypePlacement) ||
                            (gm_memory_pool_retire_serial(&RDNA4P.core) <=
                             atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire));
                        [(RDNA4Heap *)t->_hpHeap rdna4ReleaseAliasSpan:aid immediateIfIdle:immediate];
                    }
                }
            }
        }
        [_heapRetained removeAllObjects];
    }
    if (_usedHeaps.count > 0u) {
        for (RDNA4Heap *h in _usedHeaps) {
            [h rdna4UseHeapRelease];
        }
        [_usedHeaps removeAllObjects];
    }
    if (_renderPassBuf && !_renderPassBufInUse) {
        gm_rpbuf_give(_renderPassBuf);
        _renderPassBuf = NULL;
    }
    if (!_committed && _fenceUpdates.count > 0u) {
        gm_cb_complete_fence_updates(_fenceUpdates, NO, (int)VK_ERROR_UNKNOWN);
    }
    [_ioAccelSyncedTextures removeAllObjects];
    [_ioAccelWriteSyncedTextures removeAllObjects];
    [_ioAccelReadTextures removeAllObjects];
    [_ioAccelWrittenTextures removeAllObjects];
    gm_cb_res_sync_abort(&_resSyncList);
    [_retained removeAllObjects];
}

- (void)rdna4NoteSyncDemote:(RDNA4Buffer *)buf {
    if (buf && buf->_hasManaged) [_pendingSyncDemote addObject:buf];
}

- (void)rdna4FlushFromHold {
    bool expected = true;
    if (!atomic_compare_exchange_strong_explicit(&_heldOnQueue, &expected, false,
                                                memory_order_acq_rel, memory_order_acquire)) {
        return;
    }
    if (![self rdna4Finish:NULL]) rdna4_ios_end_pending_publish(_core.cb_id);
}

- (void)commit {
    if (_q) {
        [_q rdna4FlushHeldAndCommit:self];
    } else {
        if (![self rdna4Finish:NULL]) rdna4_ios_end_pending_publish(_core.cb_id);
    }
    if (atomic_load_explicit(&_needsDisplayPipeSync, memory_order_acquire)) {
        /* When DisplayPipe owns presentation for any active surface in this CB (pre-scanout,
         * different-geometry Display 1, or unscanned display write), wait for GPU +
         * IOSurface DRAM flush before returning so DisplayPipe never reads stale frames. */
        [self waitUntilCompleted];
    } else if (rdna4_is_ws() && _ioAccelWrittenTextures.count > 0u) {
        /* Ensure deferred submissions finish vkQueueSubmit + PUBLISH_WRITE before WindowServer
         * submits IOAccelDisplayPipe transactions; never block on GPU completion when the
         * timeline fence was published cleanly. */
        gm_cb_wait_submission(self);
        if (!_ioAccelSharedWritesPublished && !_encErr) {
            [self waitUntilCompleted];
        }
    }
}

static pthread_once_t g_noCommitAndHoldOnce = PTHREAD_ONCE_INIT;
static BOOL           g_noCommitAndHold = NO;
static void gm_cb_init_no_commit_and_hold(void) {
    const char *e = garnet_getenv("GARNET_NO_COMMIT_AND_HOLD");
    g_noCommitAndHold = (e && strcmp(e, "1") == 0) ? YES : NO;
}
static BOOL gm_cb_commit_and_hold_allowed(void) {
    pthread_once(&g_noCommitAndHoldOnce, gm_cb_init_no_commit_and_hold);
    return !g_noCommitAndHold;
}

- (void)commitAndHold {
    if (_committed || atomic_load_explicit(&_heldOnQueue, memory_order_acquire)) return;
    BOOL hasIosWrite = (_ioAccelWrittenTextures.count > 0u || _hasIOSWritebacks ||
                        (_iosWritebacks && _iosWritebacks.count > 0u));
    if (!hasIosWrite) {
        for (RDNA4Texture *t in _iow) {
            if (t && [t rdna4IsIOS]) {
                hasIosWrite = YES;
                break;
            }
        }
    }
    const bool canDefer = gm_cb_commit_and_hold_can_defer(
        gm_cb_commit_and_hold_allowed() ? true : false,
        _q != nil,
        _isMetal4 ? true : false,
        _encErr != nil,
        _committed ? true : false,
        atomic_load_explicit(&_heldOnQueue, memory_order_acquire),
        _presentDrawables.count > 0u,
        _eventSegments.count > 0u,
        (_pendingEventSignals.count > 0u || _fenceUpdates.count > 0u),
        (_pendingEventWaits.count > 0u || _fenceWaits.count > 0u),
        _scheduledHandlers.count > 0u,
        _completedHandlers.count > 0u,
        hasIosWrite ? true : false);
    if (!canDefer) {
        [self commit];
        return;
    }
    atomic_store_explicit(&_heldOnQueue, true, memory_order_release);
    if (_core.status < GM_CB_STATUS_COMMITTED) _core.status = GM_CB_STATUS_COMMITTED;
    [_q rdna4HoldCommandBuffer:self];
}

- (BOOL)commitAndWaitUntilSubmitted {
    [self commit];
    if (atomic_load_explicit(&_needsDisplayPipeSync, memory_order_acquire)) {
        /* When DisplayPipe owns presentation for any active surface in this CB, wait for GPU
         * completion + IOSurface DRAM flush so WindowServer never presents stale DRAM. */
        [self waitUntilCompleted];
    } else {
        [self waitUntilScheduled];
    }
    return [self status] != MTLCommandBufferStatusError;
}

static pthread_once_t g_syncWaitSchedOnce = PTHREAD_ONCE_INIT;
static BOOL           g_syncWaitSchedForced = NO;
static void gm_cb_init_sync_wait_sched(void) {
    const char *e = garnet_getenv("GARNET_SYNC_WAIT_SCHEDULED");
    g_syncWaitSchedForced = gm_cb_sync_wait_sched_policy(getprogname(), e) ? YES : NO;
}
static BOOL gm_cb_sync_wait_sched_forced(void) {
    pthread_once(&g_syncWaitSchedOnce, gm_cb_init_sync_wait_sched);
    return g_syncWaitSchedForced;
}

- (void)waitUntilScheduled {
    if (!_committed) [self commit];
    if (gm_cb_sync_wait_sched_forced()) {
        [self waitUntilCompleted];
        return;
    }
    gm_cb_wait_submission(self);
    pthread_mutex_lock(&_retireMu);
    BOOL retiringHere = _retiring && _retireThread && pthread_equal(pthread_self(), _retireThread);
    BOOL schedulingHere = _schedThread && pthread_equal(pthread_self(), _schedThread);
    dispatch_semaphore_t schedSem = _schedDoneSem;
    BOOL hasSchedHandlers = (_scheduledHandlers.count > 0u);
    pthread_mutex_unlock(&_retireMu);
    if (_iosHandoff) {
        if (!retiringHere) dispatch_group_wait(_iosHandoff, DISPATCH_TIME_FOREVER);
        if (schedSem && !retiringHere && !schedulingHere) {
            dispatch_semaphore_wait(schedSem, DISPATCH_TIME_FOREVER);
            dispatch_semaphore_signal(schedSem);
        }
        if (!_encErr && atomic_load_explicit(&_core.status, memory_order_acquire) < GM_CB_STATUS_SCHEDULED) {
            atomic_store_explicit(&_core.status, GM_CB_STATUS_SCHEDULED, memory_order_release);
        }
        return;
    }
    const bool hasNonIoAccelIosWrite = gm_cb_has_non_ioaccel_ios_write(self) ? true : false;
    const bool hasIoAccelWrites = (_ioAccelWrittenTextures.count > 0u);
    const bool hasEventSegments = gm_cb_has_unsubmitted_event_segments(
        _eventSegments.count > 0u,
        atomic_load_explicit(&_eventSegmentsSubmitted, memory_order_acquire));
    if (!gm_cb_wait_scheduled_needs_completion_ex(
            false,
            false,
            _scheduleAfterPublish ? true : false,
            false,
            hasNonIoAccelIosWrite,
            hasIoAccelWrites,
            _ioAccelSharedWritesPublished ? true : false,
            hasEventSegments,
            hasSchedHandlers ? true : false)) {
        if (schedSem && !retiringHere && !schedulingHere) {
            dispatch_semaphore_wait(schedSem, DISPATCH_TIME_FOREVER);
            dispatch_semaphore_signal(schedSem);
        }
        if (!_encErr && atomic_load_explicit(&_core.status, memory_order_acquire) < GM_CB_STATUS_SCHEDULED) {
            atomic_store_explicit(&_core.status, GM_CB_STATUS_SCHEDULED, memory_order_release);
        }
        return;
    }
    [self waitUntilCompleted];
}

- (void)waitUntilCompleted {
    atomic_store_explicit(&_syncWaiterWaiting, true, memory_order_release);
    if (!_committed) [self commit];
    gm_cb_wait_submission(self);
    if (_asyncCommitted && _retireDoneSem) {
        pthread_mutex_lock(&_retireMu);
        BOOL retiringHere = _retiring && _retireThread && pthread_equal(pthread_self(), _retireThread);
        pthread_mutex_unlock(&_retireMu);
        if (retiringHere) return;
        dispatch_semaphore_wait(_retireDoneSem, DISPATCH_TIME_FOREVER);
        dispatch_semaphore_signal(_retireDoneSem);
        return;
    }
    [self rdna4RetireCompleted];
    pthread_mutex_lock(&_retireMu);
    while (!_completed && !(_retireThread && pthread_equal(pthread_self(), _retireThread)))
        pthread_cond_wait(&_retireCond, &_retireMu);
    pthread_mutex_unlock(&_retireMu);
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    [self rdna4EnsureGfxSegment];
    gm_cb_note_managed_consumer_stages(&_core,
        VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    _hasWork = YES;
    return [self rdna4TrackFXEncoder:[[RDNA4RenderEncoder alloc] initWithCB:self descriptor:d]];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    (void)[self rdna4TrySwitchToComputeQueue];
    gm_cb_note_managed_consumer_stages(&_core,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);
    _hasWork = YES;
    return [self rdna4TrackFXEncoder:[[RDNA4ComputeEncoder alloc] initWithCB:self]];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
    (void)[self rdna4TrySwitchToComputeQueue];
    gm_cb_note_managed_consumer_stages(&_core,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);
    _hasWork = YES;
    return [self rdna4TrackFXEncoder:[[RDNA4ComputeEncoder alloc] initWithCommandBuffer:self dispatchType:dispatchType]];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)desc {
    (void)[self rdna4TrySwitchToComputeQueue];
    gm_cb_note_managed_consumer_stages(&_core,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT);
    _hasWork = YES;
    return [self rdna4TrackFXEncoder:[[RDNA4ComputeEncoder alloc] initWithCommandBuffer:self descriptor:desc]];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    [self rdna4PrepareBlitSegment];
    gm_cb_note_managed_consumer_stages(&_core, VK_PIPELINE_STAGE_TRANSFER_BIT);
    _hasWork = YES;
    return [self rdna4TrackFXEncoder:[[RDNA4BlitEncoder alloc] initWithCB:self]];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)desc {
    [self rdna4PrepareBlitSegment];
    gm_cb_note_managed_consumer_stages(&_core, VK_PIPELINE_STAGE_TRANSFER_BIT);
    _hasWork = YES;
    return [self rdna4TrackFXEncoder:[[RDNA4BlitEncoder alloc] initWithCommandBuffer:self descriptor:desc]];
}

- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder {
    [self rdna4EnsureGfxSegment];
    gm_cb_mark_indirect_argbuf_or_rt(&_core);
    (void)[self rdna4EnsureRecording];
    _hasWork = YES;
    return [self rdna4TrackFXEncoder:[[GarnetAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self descriptor:nil]];
}

- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:(MTLAccelerationStructurePassDescriptor *)desc {
    [self rdna4EnsureGfxSegment];
    gm_cb_mark_indirect_argbuf_or_rt(&_core);
    (void)[self rdna4EnsureRecording];
    _hasWork = YES;
    return [self rdna4TrackFXEncoder:[[GarnetAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self descriptor:desc]];
}

- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder {
    (void)[self rdna4EnsureRecording];
    _hasWork = YES;
    return (id<MTLResourceStateCommandEncoder>)rdna4_cb_new_resource_state_encoder(self, nil);
}

- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoderWithDescriptor:(MTLResourceStatePassDescriptor *)desc {
    (void)[self rdna4EnsureRecording];
    _hasWork = YES;
    return (id<MTLResourceStateCommandEncoder>)rdna4_cb_new_resource_state_encoder(self, desc);
}

- (instancetype)initWithMetal4Device:(id)dev command:(VkCommandBuffer)cmd {
    id superQueue = [[RDNA4MTL4SuperQueue alloc] initWithMetal4Device:dev];
    if (!superQueue) return nil;
    self = [super initWithQueue:superQueue retainedReferences:YES];
    if (!self) return nil;
    atomic_init(&_activeEncodeTracked, false);
    atomic_init(&_timelineRetireResult, 0);
    gm_cb_begin_encode_tracking(self);
    _dev = dev;
    _vk = cmd;
    _isMetal4 = YES;
    _retainedRefs = YES;
    _recording = (cmd != VK_NULL_HANDLE);
    _retained = [NSMutableArray array];
    _iow = [NSMutableArray array];
    _scheduledHandlers = [NSMutableArray array];
    _completedHandlers = [NSMutableArray array];
    _presentDrawables = [NSMutableArray array];
    _pendingEventSignals = [NSMutableArray array];
    _pendingEventWaits = [NSMutableArray array];
    _pendingSyncDemote = [NSMutableArray array];
    _deferredFbs = [NSMutableArray array];
    _deferredRps = [NSMutableArray array];
    _deferredQueryPools = [NSMutableArray array];
    _residencySnaps = [NSMutableArray array];
    _extraSegCmds = [NSMutableArray array];
    _extraSegPools = [NSMutableArray array];
    _linearInitTextures = [NSMutableArray array];
    _eventDirty = [NSMutableArray array];
    _eventFlushed = [NSMutableSet set];
    _fenceUpdates = [NSMutableArray array];
    _fenceWaits = [NSMutableArray array];
    _argumentIntents = [NSMutableArray array];
    _argumentSummaryAttempts = [NSMutableArray array];
    gm_cb_seg_queue_init(&_segQueue);
    gm_pm4_blit_cb_sync_init(&_pm4BlitSync);
    gm_cb_res_sync_init(&_resSyncList);
    gm_hazard_init(&_hazard, gm_cb_hazard_track_enabled());
    gm_cb_state_init(&_core, rdna4_resource_uid(NULL), cmd);
    gm_bytes_ring_init(&_bytesRing, RDNA4R.bytesPool.initialized ? &RDNA4R.bytesPool : NULL);
    pthread_mutex_init(&_retireMu, NULL);
    pthread_cond_init(&_retireCond, NULL);
    if (_recording && RDNA4R.ok) {
        _dbRecToken = gm_db_begin_recording(&RDNA4R.descBufMgr);
        gm_cb_sync_hic_host_writes(cmd, NO, &_hicSyncedGen, &_hicSyncedCompute);
    }
    return self;
}

- (VkCommandBuffer)rdna4TrackedVK { return _vk; }
- (NSError *)rdna4Error { return _encErr; }
- (void)rdna4RetainEncoded:(id)obj {
    if (!obj) return;
    gm_cb_track_heap_res(self, obj);
    [_retained addObject:obj];
    gm_cb_track_res_sync(self, obj, NO);
}
- (void)rdna4RetainArgument:(id)obj {
    if (!obj) return;
    gm_cb_track_heap_res(self, obj);
    [_retained addObject:obj];
    gm_cb_track_res_sync(self, obj, NO);
}
- (void)rdna4UseHeap:(id)heap {
    if (!heap) return;
    [_retained addObject:heap];
    [self rdna4MarkGlobalManagedDrain];
    if ([heap isKindOfClass:RDNA4Heap.class]) {
        RDNA4Heap *h = (RDNA4Heap *)heap;
        [h rdna4UseHeapAcquire];
        if (!_usedHeaps) _usedHeaps = [NSMutableArray array];
        [_usedHeaps addObject:h];
    }
}
- (void)rdna4UpdateFence:(id<MTLFence>)fence emitBarrier:(BOOL)emitBarrier {
    if ([fence isKindOfClass:RDNA4Fence.class]) {
        RDNA4Fence *f = (RDNA4Fence *)fence;
        atomic_store_explicit(&f->_serial, _core.cb_id, memory_order_release);
        RDNA4FenceCheckpoint *cp = [f rdna4UpdateCheckpointForCB:_core.cb_id];
        if (cp) [_fenceUpdates addObject:cp];
        [self rdna4RetainEncoded:f];
    }
    if (emitBarrier && _vk != VK_NULL_HANDLE) {
        rdna4_full_barrier_for_queue(_vk, [self rdna4CurrentSegmentIsCompute]);
        _pendingBarrierMask = 0u;
        _pendingIndirectBarrierMask = 0u;
        gm_hazard_on_barrier(&_hazard, true);
    }
}
- (void)rdna4UpdateFence:(id<MTLFence>)fence {
    [self rdna4UpdateFence:fence emitBarrier:YES];
}
- (void)rdna4WaitForFence:(id<MTLFence>)fence emitBarrier:(BOOL)emitBarrier {
    if ([fence isKindOfClass:RDNA4Fence.class]) {
        RDNA4Fence *f = (RDNA4Fence *)fence;
        RDNA4FenceCheckpoint *cp = [f rdna4WaitCheckpoint];
        if (cp) {
            int st = atomic_load_explicit(&cp->state, memory_order_acquire);
            rdna4mtl4_fence_wait_decision act = rdna4mtl4_fence_wait_action(
                st, RDNA4FenceCheckpointPending, RDNA4FenceCheckpointFailed,
                cp->_producerCBId, _core.cb_id);
            if (act == RDNA4MTL4_FENCE_WAIT_FAIL) {
                [self rdna4Fail:@"Wait on failed MTLFence checkpoint"];
            } else if (act == RDNA4MTL4_FENCE_WAIT_ENQUEUE) {
                [_fenceWaits addObject:cp];
            }
        }
        [self rdna4RetainEncoded:f];
    }
    if (emitBarrier && _vk != VK_NULL_HANDLE) {
        rdna4_full_barrier_for_queue(_vk, [self rdna4CurrentSegmentIsCompute]);
        _pendingBarrierMask = 0u;
        _pendingIndirectBarrierMask = 0u;
        gm_hazard_on_barrier(&_hazard, true);
    }
}
- (void)rdna4WaitForFence:(id<MTLFence>)fence {
    [self rdna4WaitForFence:fence emitBarrier:YES];
}
- (BOOL)rdna4HasArgumentWrites {
    if (_ended) return NO;
    return (_argumentIntents.count > 0u && rdna4_argument_summary_owners_needed(_argumentIntents)) ||
           (_argumentTable != nil);
}
- (void)rdna4ArgumentCheckpoint {
    if (_encErr || ![self rdna4HasArgumentWrites]) return;
    if (_isMetal4) {
        [self rdna4Fail:@"Metal 4 recording cannot split an argument checkpoint"];
        return;
    }
    if (_recording && _vk != VK_NULL_HANDLE && _argumentIntents.count > 0u) {
        NSError *sumErr = nil;
        NSArray *attempts = nil;
        rdna4_full_barrier(_vk);
        if (!rdna4_argument_summary_owners_encode(_argumentIntents, _vk, &attempts, &sumErr)) {
            [self rdna4Fail:sumErr ?: rdna4_err(52, @"argument checkpoint summary encoding failed")];
            return;
        }
        if (attempts.count) [_argumentSummaryAttempts addObjectsFromArray:attempts];
        [_argumentIntents removeAllObjects];
        rdna4_host_visibility_barrier(_vk);
    }
    RDNA4CommandSegment *seg = [self rdna4EnsureEventSegment];
    seg->_isCompute = _core.uses_compute_queue ? YES : NO;
    if (![self rdna4SealCurrentEventSegment]) return;
    _curSegment = [RDNA4CommandSegment new];
    [_eventSegments addObject:_curSegment];
}
- (void)rdna4ArgumentWriteRanges:(id)buf ranges:(NSArray<NSValue *> *)ranges candidates:(NSSet *)cands {
    if (_ended || _committed || atomic_load_explicit(&_heldOnQueue, memory_order_acquire)) {
        [self rdna4Fail:@"argument write intent has no open command segment"];
        return;
    }
    if (!buf || ![ranges isKindOfClass:[NSArray class]] || !ranges.count) {
        [self rdna4Fail:@"argument write intent has no ranges"];
        return;
    }
    NSUInteger bufLen = [buf respondsToSelector:@selector(length)] ? [buf length] : 0u;
    NSMutableArray<NSValue *> *normalized = [NSMutableArray arrayWithCapacity:ranges.count];
    for (id value in ranges) {
        if (![value isKindOfClass:[NSValue class]]) {
            [self rdna4Fail:@"argument write intent has a non-range value"];
            return;
        }
        NSRange range = [(NSValue *)value rangeValue];
        if (!range.length || range.location > bufLen || range.length > bufLen - range.location) {
            [self rdna4Fail:@"argument write intent range is invalid"];
            return;
        }
        [normalized addObject:[NSValue valueWithRange:range]];
    }
    [normalized sortUsingComparator:^NSComparisonResult(NSValue *left, NSValue *right) {
        NSRange a = left.rangeValue, b = right.rangeValue;
        if (a.location != b.location)
            return a.location < b.location ? NSOrderedAscending : NSOrderedDescending;
        return a.length < b.length ? NSOrderedAscending :
               a.length > b.length ? NSOrderedDescending : NSOrderedSame;
    }];
    NSMutableArray<NSValue *> *merged = [NSMutableArray arrayWithCapacity:normalized.count];
    for (NSValue *value in normalized) {
        NSRange next = value.rangeValue;
        if (merged.count && next.location <= NSMaxRange(merged.lastObject.rangeValue)) {
            NSRange cur = merged.lastObject.rangeValue;
            NSUInteger end = MAX(NSMaxRange(cur), NSMaxRange(next));
            merged[merged.count - 1u] = [NSValue valueWithRange:NSMakeRange(cur.location, end - cur.location)];
        } else {
            [merged addObject:value];
        }
    }
    NSRange first = merged.firstObject.rangeValue;
    NSRange last = merged.lastObject.rangeValue;
    NSRange envelope = NSMakeRange(first.location, NSMaxRange(last) - first.location);
    RDNA4ArgumentWriteIntent *intent = rdna4_argument_sampler_intent_ranges(buf, envelope, merged, cands, NO);
    if (!intent) {
        [self rdna4Fail:@"failed to create argument write intent"];
        return;
    }
    [self rdna4RetainArgument:buf];
    [_argumentIntents addObject:intent];
    [self rdna4MarkIndirectArgbufOrRT];
}

- (VkDescriptorSet)rdna4AllocSet:(VkDescriptorSetLayout)l {
    if (!RDNA4R.ok || l == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    if (_dp == VK_NULL_HANDLE) {
        _dp = rdna4_dp_take();
        if (_dp == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    }
    VkDescriptorSetAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = _dp,
        .descriptorSetCount = 1u,
        .pSetLayouts = &l,
    };
    VkDescriptorSet ds = VK_NULL_HANDLE;
    VkResult r = vkAllocateDescriptorSets(RDNA4R.dev, &ai, &ds);
    if (r == VK_SUCCESS) return ds;
    if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL) return VK_NULL_HANDLE;

    /* Chain a fresh recycled descriptor pool on exhaustion so CBs >256 sets never drop bindings. */
    VkDescriptorPool nextDp = rdna4_dp_take();
    if (nextDp == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    if (_extraDpCount == _extraDpCap) {
        uint32_t nc = _extraDpCap ? (_extraDpCap * 2u) : 4u;
        VkDescriptorPool *np = (VkDescriptorPool *)realloc(_extraDps, nc * sizeof(*np));
        if (!np) {
            rdna4_dp_give(nextDp);
            return VK_NULL_HANDLE;
        }
        _extraDps = np;
        _extraDpCap = nc;
    }
    _extraDps[_extraDpCount++] = _dp;
    _dp = nextDp;
    ai.descriptorPool = _dp;
    if (vkAllocateDescriptorSets(RDNA4R.dev, &ai, &ds) != VK_SUCCESS) return VK_NULL_HANDLE;
    return ds;
}

- (void)rdna4CBRead:(id)res {
    if (!res) return;
    [self rdna4RetainEncoded:res];
    if ([res isKindOfClass:RDNA4Texture.class]) {
        [self rdna4TouchLinearTexture:(RDNA4Texture *)res];
    } else if ([res isKindOfClass:RDNA4Buffer.class]) {
        [self rdna4TouchManaged:(RDNA4Buffer *)res];
    }
}
- (BOOL)rdna4IOFirstTouch:(RDNA4Texture *)tex {
    if (!tex) return NO;
    [self rdna4TouchLinearTexture:tex];
    if ([tex rdna4IsIOS]) [self rdna4HoldIOSurfaceUseCount:tex];
    return [tex rdna4LinearNeedsInit];
}
- (void)rdna4PrepareDispScanoutForCmd:(VkCommandBuffer)cmd {
    (void)cmd;
    if (_iow.count > 0u && _eventSegments.count == 0u) {
        uint32_t pubSids[16];
        uint32_t nPub = 0u;
        for (RDNA4Texture *t in _iow) {
            RDNA4Texture *root = t;
            while (root && root->_parentTex) root = root->_parentTex;
            if (!root || !root->_ios || [root rdna4IOSLinear] || root->_vsOwned || root->_ioAccelSharedVram) continue;
            if (root->_iosId && nPub < 16u) pubSids[nPub++] = root->_iosId;
        }
        if (nPub > 0u) rdna4_ios_begin_pending_publish(_core.cb_id, pubSids, nPub);
    }
    if (!rdna4_is_ws()) return;
    atomic_store_explicit(&_needsDisplayPipeSync,
                          gm_cb_compute_display_pipe_sync(self, NO) ? true : false,
                          memory_order_release);
}

- (void)rdna4NoteDispCommit {
    [self rdna4PrepareDispScanoutForCmd:VK_NULL_HANDLE];
}

- (void)rdna4CancelDispSlots {
    rdna4_ios_end_pending_publish(_core.cb_id);
}

/* Ordered commit-time host action (used by sparse vkQueueBindSparse and ICB updates):
 * seals preceding GPU commands, queues a hostOnly segment, and runs strictly in encoder
 * order during commit-time segment execution rather than prematurely during encode. */
- (BOOL)rdna4EncodeOrderedHostAction:(BOOL (^)(NSError **))action error:(NSError **)error {
    if (_isMetal4) {
        [self rdna4Fail:@"Metal 4 recording cannot run ordered host actions"];
        if (error) *error = _encErr;
        return NO;
    }
    if (_committed || atomic_load_explicit(&_heldOnQueue, memory_order_acquire) || _ended) {
        NSError *failure = rdna4_err(66, @"ordered host action encoded after command-buffer encoding ended");
        if (error) *error = failure;
        [self rdna4Fail:failure];
        return NO;
    }
    if (!action) {
        NSError *failure = rdna4_err(66, @"ordered host action block is nil");
        if (error) *error = failure;
        [self rdna4Fail:failure];
        return NO;
    }
    if (_encErr) {
        if (error) *error = _encErr;
        return NO;
    }
    RDNA4CommandSegment *prevSeg = [self rdna4EnsureEventSegment];
    prevSeg->_isCompute = _core.uses_compute_queue ? YES : NO;
    if (![self rdna4SealCurrentEventSegment]) {
        if (error) *error = _encErr;
        return NO;
    }
    RDNA4CommandSegment *hostSeg = [RDNA4CommandSegment new];
    if (!hostSeg) {
        NSError *failure = rdna4_err(66, @"ordered host action allocation failed");
        if (error) *error = failure;
        [self rdna4Fail:failure];
        return NO;
    }
    hostSeg->hostOnly = YES;
    hostSeg->ended = YES;
    hostSeg->hostAction = [action copy];
    [_eventSegments addObject:hostSeg];
    _curSegment = [RDNA4CommandSegment new];
    [_eventSegments addObject:_curSegment];
    return YES;
}

- (BOOL)rdna4NeedsMetal4LinearInit {
    for (RDNA4Texture *t in _linearInitTextures) {
        if ([t rdna4LinearNeedsInit]) return YES;
    }
    return NO;
}

- (BOOL)rdna4FinishMetal4RecordingWithLinearInit:(VkCommandBuffer)linearInit {
    _ended = YES;
    if (_encErr) return NO;
    if ([self rdna4NeedsMetal4LinearInit]) {
        if (linearInit == VK_NULL_HANDLE) {
            [self rdna4Fail:rdna4_err(55, @"Metal 4 linear image initialization missing auxiliary command buffer")];
            return NO;
        }
        NSMutableArray<RDNA4Texture *> *linTransitioned = [NSMutableArray array];
        (void)gm_cb_record_linear_init(linearInit, _linearInitTextures,
                                       _core.uses_compute_queue ? YES : NO, linTransitioned);
        if (RDNA4R.coreDev.vk.end_command_buffer) {
            VkResult er = RDNA4R.coreDev.vk.end_command_buffer(linearInit);
            if (er != VK_SUCCESS) {
                [self rdna4Fail:rdna4_err(55, [NSString stringWithFormat:@"Metal 4 linear init vkEndCommandBuffer = %d", er])];
                return NO;
            }
        }
        for (RDNA4Texture *root in linTransitioned) {
            [root setLayout:VK_IMAGE_LAYOUT_GENERAL];
        }
        _core.linear_init_cmd = linearInit;
    }
    [self rdna4FlushEventWrites:_vk];
    if (_encErr) return NO;
    /* Worst-case writeback set for Metal 4 commit-time dedupe is bounded by _iow count. */
    NSUInteger m4wbCap = _iow.count;
    uint64_t *m4wbKeys = NULL;
    uint8_t *m4wbSkip = NULL;
    if (m4wbCap > 0u) {
        m4wbKeys = (uint64_t *)calloc(m4wbCap, sizeof(uint64_t));
        m4wbSkip = (uint8_t *)calloc(m4wbCap, sizeof(uint8_t));
        if (!m4wbKeys || !m4wbSkip) { free(m4wbKeys); free(m4wbSkip); m4wbCap = 0u; }
    }
    if (m4wbCap > 0u) {
        NSUInteger wi = 0u;
        for (RDNA4Texture *t in _iow) {
            RDNA4Texture *root = t;
            while (root && root->_parentTex) root = root->_parentTex;
            if (root && root->_ios && root->_iosId != 0u &&
                !root->_ioAccelSharedVram && !root->_vsOwned && !root->_iosLinear) {
                m4wbKeys[wi] = gm_ios_plane_alias_key(root->_iosId, (uint32_t)root->_iosPlane);
            } else {
                m4wbKeys[wi] = 0ull;
            }
            wi++;
        }
        for (NSUInteger i = 0u; i < wi; ++i) {
            if (m4wbKeys[i] != 0ull && !gm_ios_writeback_dedupe_last_wins(m4wbKeys, wi, i)) m4wbSkip[i] = 1u;
        }
    }
    NSUInteger m4wi = 0u;
    for (RDNA4Texture *t in _iow) {
        const NSUInteger m4idx = m4wi++;
        if (m4wbSkip && m4idx < m4wbCap && m4wbSkip[m4idx]) continue;
        if ([_eventFlushed containsObject:t]) continue;
        if (![self rdna4RecordWriteback:t command:_vk forceSync:[t rdna4IsIOS]]) {
            [self rdna4Fail:rdna4_err(51, @"texture writeback recording failed")];
            free(m4wbKeys);
            free(m4wbSkip);
            return NO;
        }
    }
    free(m4wbKeys);
    free(m4wbSkip);
    if (_vk != VK_NULL_HANDLE && _argumentIntents.count > 0u) {
        rdna4_full_barrier(_vk);
        NSError *sumErr = nil;
        NSArray *attempts = nil;
        if (!rdna4_argument_summary_owners_encode(_argumentIntents, _vk, &attempts, &sumErr)) {
            [self rdna4Fail:sumErr ?: rdna4_err(52, @"Metal 4 argument summary encoding failed")];
            return NO;
        }
        if (attempts.count) [_argumentSummaryAttempts addObjectsFromArray:attempts];
    }
    if (_vk != VK_NULL_HANDLE) {
        rdna4_host_visibility_barrier(_vk);
    }
    (void)gm_bytes_ring_flush_bar0_if_dirty(&_bytesRing);
    return _encErr == nil;
}

- (void)rdna4AttachSharedLogState:(id)logState ringBuffer:(id)ringBuf dictionaries:(NSArray *)dicts {
    if (logState) [_retained addObject:logState];
    if (ringBuf) {
        [_retained addObject:ringBuf];
        if ([ringBuf isKindOfClass:RDNA4Buffer.class]) {
            _logRingBuf = (RDNA4Buffer *)ringBuf;
            _logBufferAddr = [_logRingBuf gpuAddress];
        }
    }
    if (dicts) [_retained addObject:dicts];
}

- (uint64_t)rdna4LogBufferAddress {
    if (_logBufferAddr != 0ull) return _logBufferAddr;
    if (_logRingBuf) {
        _logBufferAddr = [_logRingBuf gpuAddress];
    }
    return _logBufferAddr;
}

- (void)rdna4AttachResidencySnapshot:(RDNA4ResidencySnapshot *)snap {
    if (snap) {
        [_residencySnaps addObject:snap];
        gm_residency_attach_to_cb(&snap->_core, &_core);
        for (RDNA4Heap *h in snap->_heaps) {
            [h rdna4UseHeapAcquire];
            if (!_usedHeaps) _usedHeaps = [NSMutableArray array];
            [_usedHeaps addObject:h];
        }
    }
}

- (void)rdna4CollectMetal4SurfaceIDs:(NSMutableSet *)outIds {
    if (!outIds) return;
    for (RDNA4Texture *t in _iow) {
        if (t->_iosId) [outIds addObject:@(t->_iosId)];
    }
    for (RDNA4Texture *t in _ioAccelWrittenTextures) {
        if (t->_iosId) [outIds addObject:@(t->_iosId)];
    }
}

- (uint32_t)rdna4CopyMetal4ExtWaits:(VkSemaphore *)sems
                               vals:(uint64_t *)vals
                             stages:(VkPipelineStageFlags *)stages
                           maxCount:(uint32_t)maxCount {
    if (!sems || !vals || !stages || maxCount == 0u || _core.ext_wait_count == 0u) return 0u;
    const uint32_t n = (_core.ext_wait_count < maxCount) ? _core.ext_wait_count : maxCount;
    for (uint32_t i = 0u; i < n; ++i) {
        sems[i] = _core.ext_wait_sems[i];
        vals[i] = _core.ext_wait_vals[i];
        stages[i] = _core.ext_wait_stages[i];
    }
    return n;
}

- (void)rdna4BeginAsyncResSyncCommit {
    gm_cb_res_sync_begin_async_commit(&_resSyncList);
}

- (void)rdna4AbortAsyncResSyncCommit {
    gm_cb_res_sync_abort(&_resSyncList);
}

- (void)rdna4PublishMetal4Submission:(uint64_t)epoch
                       syncobjHandle:(uint32_t)syncobjHandle
                          fenceValue:(uint64_t)fenceValue {
    [self rdna4StampCommittedWritebackGens];
    if (_core.linear_init_cmd != VK_NULL_HANDLE) {
        for (RDNA4Texture *t in _linearInitTextures) {
            if ([t rdna4LinearNeedsInit]) [t rdna4LinearDidSubmit];
        }
        _core.linear_init_cmd = VK_NULL_HANDLE;
    }
    for (id intent in _argumentIntents) {
        rdna4_argument_sampler_submit(intent, epoch);
    }
    if (RDNA4R.ok) {
        if (!_pser) _pser = gm_memory_pool_next_serial(&RDNA4P.core);
        gm_cb_end_encode_tracking(self, NO);
        if (_dbRecToken != 0ull) {
            (void)gm_db_commit_recording(&RDNA4R.descBufMgr, _dbRecToken, _pser);
            _dbRecToken = 0ull;
        }
        gm_hotpath_note_submit_serial(&RDNA4R.hotpathRouter, _pser);
    gm_cb_res_sync_commit(&_resSyncList, _pser);
    }
    if (rdna4mtl4_ioaccel_publish_on_submit(_ioAccelWrittenTextures.count > 0u,
                                            _ioAccelSharedWritesPublished ? true : false,
                                            syncobjHandle, fenceValue)) {
        (void)[self rdna4PublishIOAccelSharedWritesWithSyncobj:syncobjHandle fenceValue:fenceValue];
    }
}

- (NSArray *)rdna4Metal4FenceUpdates {
    return _fenceUpdates ? [_fenceUpdates copy] : @[];
}

- (NSArray *)rdna4Metal4FenceWaits {
    return _fenceWaits ? [_fenceWaits copy] : @[];
}

- (void)rdna4FailMetal4FenceUpdates:(VkResult)fault {
    gm_cb_complete_fence_updates(_fenceUpdates, NO, (int)fault);
}

- (void)rdna4RetireMetal4Recording {
    const BOOL ok = (_encErr == nil && _core.status != GM_CB_STATUS_ERROR) &&
        gm_cb_publish_iosurface_staging(self, _iosWritebacks, NO);
    if (rdna4mtl4_ioaccel_publish_on_retire(_ioAccelWrittenTextures.count > 0u,
                                            _ioAccelSharedWritesPublished ? true : false,
                                            ok ? true : false)) {
        (void)[self rdna4PublishIOAccelSharedWritesWithSyncobj:0u fenceValue:0ull];
    }
    _core.ext_wait_count = 0u;
    if (_iow.count && ok) gm_cb_publish_iosurfaces(self, _iow, _iosWritebacks);
    NSArray *internalCompH = _internalCompletedHandlers.count ? [_internalCompletedHandlers copy] : nil;
    [_internalCompletedHandlers removeAllObjects];
    if (ok) {
        for (void (^ih)(void) in internalCompH) ih();
    }
    gm_cb_complete_fence_updates(_fenceUpdates, ok, (int)VK_ERROR_UNKNOWN);
    if (_argumentSummaryAttempts.count) {
        for (id attempt in _argumentSummaryAttempts) {
            NSError *sumErr = nil;
            (void)rdna4_argument_summary_owners_finish(attempt, ok, _pser, &sumErr);
        }
        [_argumentSummaryAttempts removeAllObjects];
    }
    if (ok && _hicSyncedGen != 0ull) {
        gm_vk_complete_hic_host_sync(&RDNA4R.coreDev, _hicSyncedCompute ? true : false, _hicSyncedGen);
        _hicSyncedGen = 0ull;
    }
    _vk = VK_NULL_HANDLE;
    _core.vk_cmd = VK_NULL_HANDLE;
    _core.linear_init_cmd = VK_NULL_HANDLE;
    [self rdna4PoolDone];
    if (RDNA4R.ok) {
        uint64_t globalDoneSer = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
        (void)gm_hotpath_reap_completed_serial(&RDNA4R.hotpathRouter, globalDoneSer);
    }
}

- (BOOL)rdna4HasResidency { return _residencySnaps.count > 0; }
- (BOOL)rdna4HasIOTouches { return _iow.count > 0; }
- (BOOL)rdna4CurrentSegmentIsCompute { return _core.uses_compute_queue ? YES : NO; }
- (void)rdna4FlushManagedBuffer:(RDNA4Buffer *)buf endPass:(void (^)(void))endPass {
    if (buf && buf->_hasManaged && [buf rdna4ManagedHasDirty]) {
        if (endPass) endPass();
        [self rdna4TouchManaged:buf];
    }
}

- (void)rdna4NotePendingBarrier:(uint32_t)dirtyMask {
    _pendingBarrierMask |= dirtyMask;
    _pendingIndirectBarrierMask |= dirtyMask;
    if ((dirtyMask & ~GARNET_SEG_DIRTY_COMPUTE) != 0u) {
        gm_hazard_mark_indirect_saturated(&_hazard);
    }
}

static void gm_cb_emit_pending_barrier(VkCommandBuffer cmd, uint32_t dirty, VkPipelineStageFlags dstStage,
                                       VkAccessFlags dstAccess, BOOL isComputeQueue) {
    if (cmd == VK_NULL_HANDLE || !dirty || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkPipelineStageFlags srcStage = 0u;
    VkAccessFlags srcAccess = 0u;
    if (dirty & GARNET_SEG_DIRTY_FULL) {
        srcStage = isComputeQueue
            ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
            : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        srcAccess = VK_ACCESS_MEMORY_WRITE_BIT;
    } else {
        if (dirty & GARNET_SEG_DIRTY_COMPUTE) {
            srcStage |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            srcAccess |= VK_ACCESS_SHADER_WRITE_BIT;
        }
        if (dirty & GARNET_SEG_DIRTY_TRANSFER) {
            srcStage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
            srcAccess |= VK_ACCESS_TRANSFER_WRITE_BIT;
        }
        if (!isComputeQueue && (dirty & GARNET_SEG_DIRTY_GRAPHICS)) {
            srcStage |= VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
            srcAccess |= VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        }
        if (!isComputeQueue && (dirty & GARNET_SEG_DIRTY_RT)) {
            srcStage |= VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR |
                        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
            srcAccess |= VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        }
        if (srcStage == 0u) {
            srcStage = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            srcAccess = VK_ACCESS_MEMORY_WRITE_BIT;
        }
    }
    if (isComputeQueue) {
        dstStage &= (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                     VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_HOST_BIT);
        if (dstStage == 0u) dstStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = srcAccess,
        .dstAccessMask = dstAccess,
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, srcStage, dstStage, 0u, 1u, &mb, 0u, NULL, 0u, NULL);
}

- (BOOL)rdna4HasPendingBarrierForComputeConcurrent:(BOOL)allowConcurrent GM_OBJC_DIRECT {
    uint32_t dirty = _pendingBarrierMask;
    if (allowConcurrent) dirty &= ~GARNET_SEG_DIRTY_COMPUTE;
    return dirty != 0u;
}

- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute concurrent:(BOOL)allowConcurrent indirect:(BOOL)indirect indirectBuf:(RDNA4Buffer *)indBuf indirectOff:(NSUInteger)indOff {
    if (cmd == VK_NULL_HANDLE) return;
    gm_cb_sync_hic_host_writes(cmd, _core.uses_compute_queue ? YES : NO,
                               &_hicSyncedGen, &_hicSyncedCompute);
    uint32_t dirty = _pendingBarrierMask;
    if (allowConcurrent) dirty &= ~GARNET_SEG_DIRTY_COMPUTE;
    if (indirect) dirty |= _pendingIndirectBarrierMask;
    if (forceCompute) dirty |= GARNET_SEG_DIRTY_COMPUTE;
    if (!dirty) return;
    VkBuffer vkIndBuf = VK_NULL_HANDLE;
    uint64_t vkIndOff = 0ull;
    uint64_t vkIndSz = 0ull;
    if (indirect && indBuf) {
        VkBuffer b = [indBuf vkBuffer];
        uint64_t baseOff = (uint64_t)[indBuf rdna4VkOffset];
        uint64_t len = (uint64_t)indBuf->_len;
        if (b != VK_NULL_HANDLE && (uint64_t)indOff <= len && (len - (uint64_t)indOff) >= 12ull &&
            !__builtin_add_overflow(baseOff, (uint64_t)indOff, &vkIndOff)) {
            vkIndBuf = b;
            vkIndSz = 12ull;
        }
    }
    gm_cb_emit_compute_barrier(&RDNA4R.coreDev, cmd, dirty,
                               _core.uses_compute_queue ? true : false,
                               indirect ? true : false,
                               vkIndBuf, vkIndOff, vkIndSz);
    const bool coversIndirectGlobal = (indirect && (vkIndBuf == VK_NULL_HANDLE || vkIndSz == 0ull));
    _pendingBarrierMask &= ~dirty;
    if (coversIndirectGlobal) {
        _pendingIndirectBarrierMask = 0u;
    }
    gm_hazard_on_barrier(&_hazard, coversIndirectGlobal);
}

- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute concurrent:(BOOL)allowConcurrent indirect:(BOOL)indirect {
    [self rdna4FlushPendingBarrierForCompute:cmd forceCompute:forceCompute concurrent:allowConcurrent indirect:indirect indirectBuf:nil indirectOff:0];
}

- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute concurrent:(BOOL)allowConcurrent {
    [self rdna4FlushPendingBarrierForCompute:cmd forceCompute:forceCompute concurrent:allowConcurrent indirect:NO];
}

- (void)rdna4FlushPendingBarrierForCompute:(VkCommandBuffer)cmd forceCompute:(BOOL)forceCompute {
    [self rdna4FlushPendingBarrierForCompute:cmd forceCompute:forceCompute concurrent:NO indirect:NO];
}

- (void)rdna4FlushPendingBarrierForTransferPreserveNative:(BOOL)preserveNative {
    (void)preserveNative;
    if (_vk == VK_NULL_HANDLE) return;
    gm_cb_sync_hic_host_writes(_vk, _core.uses_compute_queue ? YES : NO,
                               &_hicSyncedGen, &_hicSyncedCompute);
    if (!_pendingBarrierMask) return;
    gm_cb_emit_pending_barrier(
        _vk, _pendingBarrierMask,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        _core.uses_compute_queue ? YES : NO);
    _pendingBarrierMask = 0u;
    gm_hazard_on_barrier(&_hazard, false);
}

- (void)rdna4FlushPendingBarrierForGraphics {
    if (_vk == VK_NULL_HANDLE) return;
    gm_cb_sync_hic_host_writes(_vk, NO, &_hicSyncedGen, &_hicSyncedCompute);
    uint32_t dirty = _pendingBarrierMask | _pendingIndirectBarrierMask;
    if (!dirty) return;
    gm_cb_emit_pending_barrier(
        _vk, dirty,
        VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        NO);
    _pendingBarrierMask = 0u;
    _pendingIndirectBarrierMask = 0u;
    gm_hazard_on_barrier(&_hazard, true);
}

- (void)rdna4FlushPendingBarrierForAll {
    if (_vk == VK_NULL_HANDLE) return;
    gm_cb_sync_hic_host_writes(_vk, _core.uses_compute_queue ? YES : NO,
                               &_hicSyncedGen, &_hicSyncedCompute);
    uint32_t dirty = _pendingBarrierMask | _pendingIndirectBarrierMask;
    if (!dirty) return;
    gm_cb_emit_pending_barrier(
        _vk, dirty,
        _core.uses_compute_queue
            ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
               VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
            : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        _core.uses_compute_queue ? YES : NO);
    _pendingBarrierMask = 0u;
    _pendingIndirectBarrierMask = 0u;
    gm_hazard_on_barrier(&_hazard, true);
}

- (id)rdna4TrackFXEncoder:(id)encoder {
    if (!rdna4_is_ws()) _fxEncoder = encoder;
    return encoder;
}

- (VkResult)rdna4EncodeFX:(const GarnetFXImageBinding *)bindings
                    count:(NSUInteger)count
                    fence:(id<MTLFence>)fence
                  history:(RDNA4Fence *)history
                    owner:(id)owner
                   record:(VkResult (^)(VkCommandBuffer, const garnet_fx_image_t *, garnet_fx_submission_t *))record {
    enum { maxImages = 16 };
    if (!bindings || !count || count > maxImages || !record || !owner || rdna4_is_ws() ||
        _ended || _committed || atomic_load_explicit(&_heldOnQueue, memory_order_acquire) || _encErr) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    id device = [self device];
    if (fence && (![fence isKindOfClass:RDNA4Fence.class] || [fence device] != device)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    RDNA4Texture *textures[maxImages] = { nil };
    garnet_fx_image_t images[maxImages];
    memset(images, 0, sizeof(images));
    VkImageLayout previous[maxImages] = { VK_IMAGE_LAYOUT_UNDEFINED };
    VkImageLayout after[maxImages] = { VK_IMAGE_LAYOUT_UNDEFINED };
    for (NSUInteger index = 0u; index < count; ++index) {
        id<MTLTexture> texture = bindings[index].texture;
        VkFormat format = bindings[index].formatOverride;
        BOOL writable = (format != VK_FORMAT_UNDEFINED);
        if (!texture && !writable) continue;
        if (![texture isKindOfClass:RDNA4Texture.class] || [texture device] != device) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        textures[index] = (RDNA4Texture *)texture;
        if (![textures[index] rdna4FXImage:&images[index] writable:writable] ||
            (writable && images[index].format != format)) {
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        }
        for (NSUInteger prior = 0u; prior < index; ++prior) {
            if (!textures[prior] || (!writable && bindings[prior].formatOverride == VK_FORMAT_UNDEFINED)) continue;
            IOSurfaceRef surf = [textures[index] rdna4UCSurface];
            if (images[index].image == images[prior].image ||
                (surf && surf == [textures[prior] rdna4UCSurface])) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
    }

    GarnetFXRetirement *retirement = [GarnetFXRetirement new];
    if (!retirement) return VK_ERROR_OUT_OF_HOST_MEMORY;
    retirement->owner = owner;

    id<MTLCommandEncoder> encoder = _fxEncoder;
    _fxEncoder = nil;
    [encoder endEncoding];
    [self rdna4EnsureGfxSegment];
    if (![self rdna4EnsureRecording]) return VK_ERROR_INITIALIZATION_FAILED;
    if (fence) [self rdna4WaitForFence:fence];
    if (history) [self rdna4WaitForFence:(id<MTLFence>)history];
    if (_encErr) return VK_ERROR_INITIALIZATION_FAILED;

    for (NSUInteger index = 0u; index < count; ++index) {
        if (textures[index]) previous[index] = [textures[index] layout];
    }

    VkResult result = VK_SUCCESS;
    for (NSUInteger index = 0u; index < count; ++index) {
        RDNA4Texture *texture = textures[index];
        if (!texture) continue;
        BOOL writable = (bindings[index].formatOverride != VK_FORMAT_UNDEFINED);
        [self rdna4RetainEncoded:texture];
        [self rdna4TouchLinearTexture:texture];
        if (writable) {
            rdna4_cb_mark_texture_written(self, texture);
            [self rdna4IOWritten:texture];
        } else if (rdna4_cb_needs_texture_upload(self, texture, 0ull)) {
            rdna4_cb_sync_texture_upload(self, _vk, texture, NO, 0ull);
        }
        if (_encErr) { result = VK_ERROR_INITIALIZATION_FAILED; break; }
        images[index].layout = [texture layout];
        result = garnet_fx_image_plan(&images[index],
                                      ([texture rdna4IOSLinear] || [texture rdna4BufLinear]) ? true : false,
                                      bindings[index].formatOverride, &after[index]);
        if (result != VK_SUCCESS) break;
    }

    if (result == VK_SUCCESS) {
        VkCommandBuffer command = [self vk];
        rdna4_full_barrier(command);
        for (NSUInteger index = 0u; index < count; ++index) {
            if (textures[index]) rdna4_tex_to(command, textures[index], images[index].layout);
        }
        [self rdna4RetainEncoded:retirement];
        _hasWork = YES;
        result = record(command, images, &retirement->submission);
        if (result == VK_SUCCESS) {
            for (NSUInteger index = 0u; index < count; ++index) {
                if (textures[index]) rdna4_tex_to(command, textures[index], after[index]);
            }
            rdna4_full_barrier(command);
            if (fence) [self rdna4UpdateFence:fence];
            if (history) [self rdna4UpdateFence:(id<MTLFence>)history];
            if (_encErr) result = VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    if (result != VK_SUCCESS) {
        for (NSUInteger index = 0u; index < count; ++index) {
            if (textures[index]) [textures[index] setLayout:previous[index]];
        }
        [self rdna4Fail:[NSString stringWithFormat:@"MetalFX recording failed (%d)", result]];
    }
    return result;
}

- (BOOL)rdna4FillSet:(VkDescriptorSet)set bindings:(const RDNA4PB *)pb count:(uint32_t)n state:(const RDNA4StageState *)st stage:(const char *)nm {
    (void)nm;
    if (!RDNA4R.ok || set == VK_NULL_HANDLE || !pb || !n || !st) return YES;
    VkWriteDescriptorSet writes[64];
    VkDescriptorBufferInfo binfo[64];
    VkDescriptorImageInfo iinfo[64];
    VkBufferView tviews[64];
    VkWriteDescriptorSetAccelerationStructureKHR asw[64];
    VkAccelerationStructureKHR ash[64];
    uint32_t nw = 0u;
    for (uint32_t i = 0u; i < n && nw < 64u; ++i) {
        const RDNA4PB *b = &pb[i];
        if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            if (b->addressTable) {
                rdna4_buffer_table addresses = {0};
                for (uint32_t j = 0u; j < 31u; ++j) {
                    RDNA4Buffer *sb = st->buf[j].b;
                    if (!sb) continue;
                    uint64_t base = [sb rdna4InternalGpuAddress];
                    if (!rdna4_buffer_table_set(&addresses, j, base, [sb length], st->buf[j].off,
                                                [sb rdna4HostReadOnly])) {
                        [self rdna4Fail:@"buffer-address table contains an invalid bound resource"];
                        return NO;
                    }
                    [self rdna4RetainEncoded:sb];
                }
                RDNA4Buffer *tableBuf = nil;
                NSUInteger tableOff = 0u;
                if (![self rdna4Bytes:&addresses length:sizeof(addresses) buffer:&tableBuf offset:&tableOff]) {
                    return NO;
                }
                binfo[nw] = (VkDescriptorBufferInfo){
                    .buffer = [tableBuf vkBuffer],
                    .offset = (VkDeviceSize)[tableBuf rdna4VkOffset] + (VkDeviceSize)tableOff,
                    .range = (VkDeviceSize)sizeof(addresses),
                };
            } else if (b->stageResourceMetadata) {
                uint32_t metaFlags[256] = {0};
                RDNA4Buffer *metaBuf = nil;
                NSUInteger metaOff = 0u;
                if (![self rdna4Bytes:metaFlags length:sizeof(metaFlags) buffer:&metaBuf offset:&metaOff]) {
                    return NO;
                }
                binfo[nw] = (VkDescriptorBufferInfo){
                    .buffer = [metaBuf vkBuffer],
                    .offset = (VkDeviceSize)[metaBuf rdna4VkOffset] + (VkDeviceSize)metaOff,
                    .range = (VkDeviceSize)sizeof(metaFlags),
                };
            } else {
                uint32_t slot = b->binding < 31u ? b->binding : 0u;
                RDNA4Buffer *rb = st->buf[slot].b;
                RDNA4Buffer *useBuf = rb ?: rdna4_dummy_buffer(_dev);
                VkBuffer vkb = useBuf ? [useBuf vkBuffer] : VK_NULL_HANDLE;
                VkDeviceSize off = rb ? ((VkDeviceSize)[rb rdna4VkOffset] + (VkDeviceSize)st->buf[slot].off) : 0u;
                VkDeviceSize rng = 256u;
                if (rb) {
                    uint64_t len = (uint64_t)[rb length];
                    uint64_t rem = (st->buf[slot].off < len) ? (len - st->buf[slot].off) : 16ull;
                    if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                        uint64_t cap = RDNA4R.lim.maxUniformBufferRange ?: 65536ull;
                        rng = (VkDeviceSize)(rem > cap ? cap : rem);
                    } else {
                        uint64_t cap = RDNA4R.lim.maxStorageBufferRange ?: rem;
                        rng = (VkDeviceSize)(rem > cap ? cap : rem);
                    }
                }
                binfo[nw] = (VkDescriptorBufferInfo){ .buffer = vkb, .offset = off, .range = rng };
            }
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set, .dstBinding = b->binding, .descriptorCount = 1u,
                .descriptorType = b->type, .pBufferInfo = &binfo[nw],
            };
            nw++;
        } else if (b->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                   b->type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
            uint32_t slot = (b->binding >= 32u && b->binding < 160u) ? (b->binding - 32u) : (b->binding < 128u ? b->binding : 0u);
            RDNA4Texture *rt = st->tex[slot] ?: rdna4_dummy_texture(_dev);
            VkImageView iv = rt ? [rt vkView] : VK_NULL_HANDLE;
            VkImageLayout lay = (b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                ? VK_IMAGE_LAYOUT_GENERAL : rdna4_use_layout(rt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            iinfo[nw] = (VkDescriptorImageInfo){ .imageView = iv, .imageLayout = lay };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set, .dstBinding = b->binding, .descriptorCount = 1u,
                .descriptorType = b->type, .pImageInfo = &iinfo[nw],
            };
            nw++;
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
                   b->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) {
            uint32_t slot = (b->binding >= 32u && b->binding < 160u) ? (b->binding - 32u) : (b->binding < 128u ? b->binding : 0u);
            RDNA4Texture *rt = st->tex[slot];
            VkBufferView bv = (rt && [rt rdna4IsTexel]) ? [rt rdna4TexelView] : VK_NULL_HANDLE;
            if (bv != VK_NULL_HANDLE) {
                tviews[nw] = bv;
                writes[nw] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = set, .dstBinding = b->binding, .descriptorCount = 1u,
                    .descriptorType = b->type, .pTexelBufferView = &tviews[nw],
                };
                nw++;
            }
        } else if (b->type == VK_DESCRIPTOR_TYPE_SAMPLER) {
            uint32_t slot = (b->binding >= 160u && b->binding < 176u) ? (b->binding - 160u) : (b->binding < 16u ? b->binding : 0u);
            RDNA4SamplerState *rs = st->smp[slot] ?: rdna4_dummy_sampler(_dev);
            iinfo[nw] = (VkDescriptorImageInfo){ .sampler = rs ? [rs vkSampler] : VK_NULL_HANDLE };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set, .dstBinding = b->binding, .descriptorCount = 1u,
                .descriptorType = b->type, .pImageInfo = &iinfo[nw],
            };
            nw++;
        } else if (b->type == VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR) {
            uint32_t slot = b->binding < 31u ? b->binding : 0u;
            id raw = (id)st->buf[slot].b;
            VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
            if (raw && [raw respondsToSelector:@selector(rdna4VkAccelerationStructure)]) {
                handle = [(GarnetAccelerationStructure *)raw rdna4VkAccelerationStructure];
            }
            if (handle != VK_NULL_HANDLE || RDNA4R.nullDescriptors) {
                ash[nw] = handle;
                asw[nw] = (VkWriteDescriptorSetAccelerationStructureKHR){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                    .accelerationStructureCount = 1u,
                    .pAccelerationStructures = &ash[nw],
                };
                writes[nw] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .pNext = &asw[nw],
                    .dstSet = set, .dstBinding = b->binding, .descriptorCount = 1u,
                    .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
                };
                nw++;
            }
        }
    }
    if (nw > 0u) vkUpdateDescriptorSets(RDNA4R.dev, nw, writes, 0u, NULL);
    return YES;
}

@end
