/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_command.mm - Pure-native Objective-C++ Metal command queue and
 * command buffer implementations over NativeComputeRunner and NativeGfxRunner.
 */
#import "gm_native_objc_log.h"
#import "gm_native_objc_gl.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_resource.h"
#import "gm_native_objc_counters.h"
#import "gm_native_objc_drawable.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_residency.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_texture.h"

#include "gm_nir_meta_compute.h"

#include <thread>
#include <unordered_set>
#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <unordered_map>
#include <vector>

namespace gm::native::mtl {

inline constexpr uint64_t kStagingRingBytes = 1024ull * 1024ull;     /* 1 MiB per staging ring chunk */
inline constexpr uint64_t kStagingRingMaxSliceBytes = 64ull * 1024ull;

/* Caller holds core.runnerMutex. Lazily compiles and caches the built-in GFX12
 * vectorized 16B/lane buffer_copy (6 SGPRs) or buffer_fill (5 SGPRs) meta kernel. */
static const gm::native::NativeCompiledKernel *ensure_meta_buffer_blit_kernel_locked(
    GarnetDeviceCore &core, bool isFill, std::string &outError) {
    if (!core.runner || !core.runner->radeon_info()) {
        outError = "compute runner unavailable for meta buffer blit";
        return nullptr;
    }
    bool &ready = isFill ? core.metaBufferFillReady : core.metaBufferCopyReady;
    gm::native::NativeCompiledKernel &cached = isFill ? core.metaBufferFill : core.metaBufferCopy;
    if (ready) {
        return &cached;
    }
    const enum radeon_family family = core.runner->radeon_info()->family;
    gm_meta_compile_options mopts{};
    mopts.record_asm = false;
    mopts.record_ir = false;
    gm_aco_compiled_shader compiled = isFill
        ? gm_meta_compile_buffer_fill(family, mopts)
        : gm_meta_compile_buffer_copy(family, mopts);
    if (!compiled.ok || compiled.code.empty()) {
        outError = compiled.error.empty()
                       ? (isFill ? "gm_meta_compile_buffer_fill failed"
                                 : "gm_meta_compile_buffer_copy failed")
                       : compiled.error;
        return nullptr;
    }
    const uint32_t expectedSgprs = isFill ? 5u : 6u;
    if ((compiled.num_user_sgprs != 0u && compiled.num_user_sgprs != expectedSgprs) ||
        compiled.config.scratch_bytes_per_wave != 0u || compiled.config.lds_size != 0u) {
        outError = "unexpected meta buffer blit kernel ABI";
        return nullptr;
    }
    gm::native::NativeShaderUploadDesc udesc;
    udesc.name = isFill ? "gm_meta_buffer_fill" : "gm_meta_buffer_copy";
    udesc.code = compiled.code.data();
    udesc.code_dwords = compiled.code.size();
    udesc.exec_size_bytes = compiled.exec_size;
    udesc.wave_size = compiled.wave_size ? compiled.wave_size : 64u;
    udesc.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    udesc.num_sgprs = compiled.config.num_sgprs;
    udesc.num_shared_vgprs = compiled.config.num_shared_vgprs;
    udesc.spilled_vgprs = compiled.config.spilled_vgprs;
    udesc.spilled_sgprs = compiled.config.spilled_sgprs;
    udesc.float_mode = compiled.config.float_mode;
    udesc.lds_bytes = 0u;
    udesc.scratch_bytes_per_wave = 0u;
    udesc.wgp_mode = compiled.config.wgp_mode;
    udesc.num_user_sgprs = expectedSgprs;
    udesc.inline_buffer_mask = 0u;
    udesc.uses_tg_size_sgpr = false;
    udesc.uses_grid_tiles = false;
    if (!core.runner->upload_compiled_shader(udesc, cached, outError)) {
        return nullptr;
    }
    ready = true;
    return &cached;
}

static bool ensure_staging_chunk(GarnetDeviceCore &core, uint64_t min_bytes = kStagingRingBytes) {
    /* Caller holds core.stagingMutex. */
    if (!core.stagingChunkBOs.empty() && core.stagingRing.chunk_count() > 0u) {
        return true;
    }
    if (core.stagingRing.chunk_count() == 0u) {
        core.stagingRing.reset(256ull, gm::native::NativeChunkedStagingRing::kDefaultMaxChunks);
        core.stagingGenTracker.reset();
    }
    const uint64_t cap = std::max<uint64_t>(kStagingRingBytes, min_bytes);
    gm::native::NativeBuffer bo = {};
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(core.runnerMutex);
        if (!core.runner || !core.runner->is_initialized()) {
            return false;
        }
        if (!core.runner->alloc_buffer(cap, false, bo, err)) {
            return false;
        }
        if (!bo.cpu) {
            core.runner->free_buffer(bo);
            return false;
        }
    }
    if (core.stagingRing.add_chunk(bo.size) == UINT32_MAX) {
        std::lock_guard<std::mutex> runLock(core.runnerMutex);
        if (core.runner) core.runner->free_buffer(bo);
        return false;
    }
    core.stagingChunkBOs.push_back(bo);
    return true;
}

static bool grow_staging_chunk(GarnetDeviceCore &core, uint64_t min_bytes = kStagingRingBytes) {
    /* Caller holds core.stagingMutex. */
    if (!core.stagingRing.can_add_chunk()) {
        return false;
    }
    const uint64_t cap = std::max<uint64_t>(kStagingRingBytes, min_bytes);
    gm::native::NativeBuffer bo = {};
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(core.runnerMutex);
        if (!core.runner || !core.runner->is_initialized()) {
            return false;
        }
        if (!core.runner->alloc_buffer(cap, false, bo, err)) {
            return false;
        }
        if (!bo.cpu) {
            core.runner->free_buffer(bo);
            return false;
        }
    }
    if (core.stagingRing.add_chunk(bo.size) == UINT32_MAX) {
        std::lock_guard<std::mutex> runLock(core.runnerMutex);
        if (core.runner) core.runner->free_buffer(bo);
        return false;
    }
    core.stagingChunkBOs.push_back(bo);
    return true;
}

static void retire_staging_gen_locked(GarnetDeviceCore &core, uint64_t gen) {
    /* Caller holds core.stagingMutex. O(1) amortized contiguous watermark advance. */
    if (gen == 0ull) {
        return;
    }
    const uint64_t watermark = core.stagingGenTracker.mark_retired(gen);
    (void)core.stagingRing.reclaim(watermark);
}

struct PendingAsyncCompletion {
    std::vector<gm::native::PendingGpuTicket> tickets;
    std::vector<GarnetNativeEvent *> kernelSignaledEvents;
    std::vector<std::pair<GarnetNativeEvent *, uint64_t>> hostSignalEvents;
    std::vector<std::pair<GarnetNativeFence *, uint64_t>> hostSignalFences;
    std::vector<GarnetNativeTexture *> iosurfaceWriteSyncTextures;
    std::vector<GarnetNativeTexture *> repitchedWriteSyncTextures;
    std::vector<std::shared_ptr<gm::native::NativeTimelineEvent>> importedWaitTimelines;
    bool hasUnpublishedIoSurfaceWrite = false;
    uint64_t timeoutNS = 10000000000ull;
};

enum class ExecBatchKind : uint8_t {
    Compute = 0,
    BlitCopy = 1,
    BlitFill = 2,
    External = 3,
    SignalEvent = 4,
    WaitEvent = 5,
    SignalFence = 6,
    WaitFence = 7,
    SampleTimestamp = 9,
    RenderPass = 10,
    AsyncWork = 11,
};

struct PendingDrawable {
    id drawable = nil;
    CFTimeInterval presentTime = 0.0;
    CFTimeInterval minimumDuration = 0.0;
};

struct ExecBatch {
    ExecBatchKind kind = ExecBatchKind::Compute;
    std::vector<ComputeDispatchItem> dispatches;
    std::vector<BlitCopyItem> copies;
    std::vector<BlitFillItem> fills;
    NSError * _Nullable (^externalBlock)(void) = nil;
    NSError * _Nullable (^renderBlock)(const RenderPassSubmitCtx &, RenderPassSubmitOut &) = nil;
    NSError * _Nullable (^asyncWorkBlock)(RenderPassSubmitOut &) = nil;
    bool renderHasTaskDraws = false;
    bool renderWritesIoAccelVram = false;
    GarnetNativeEvent *event = nil;
    GarnetNativeFence *fence = nil;
    GarnetNativeCounterSampleBuffer *counterBuffer = nil;
    NSUInteger sampleIndex = 0u;
    uint64_t tsDstGpuVA = 0ull;
    bool tsInvL2 = false;
    uint64_t syncValue = 0ull;
    uint64_t waitTimeoutMS = 0ull; /* 0: default bound */
    bool barrierAtEnd = false;    /* later work must see everything this batch wrote */
    bool onComputeRing = false;   /* AsyncWork that submits to the compute ring */
    std::vector<std::pair<GarnetNativeTexture *, bool>> surfaces; /* texture, written */
};

inline constexpr uint64_t kDefaultSyncWaitTimeoutMS = 10000ull;

/* One IB holds this many regions; a dispatch with partial threadgroups can take eight. */
inline constexpr size_t kMaxRegionsPerComputeIb = 256u;

/* Joins `items` to the compute batch before them, or starts one. */
static void append_compute_items(std::vector<ExecBatch> &out, std::vector<ComputeDispatchItem> &&items) {
    size_t last = out.size();
    while (last && out[last - 1u].kind == ExecBatchKind::SignalFence) --last;
    if (!last || out[last - 1u].kind != ExecBatchKind::Compute) {
        out.emplace_back().kind = ExecBatchKind::Compute;
        last = out.size();
    }
    if (!items.empty()) items.front().barrierBefore = true;
    auto &to = out[last - 1u].dispatches;
    std::move(items.begin(), items.end(), std::back_inserter(to));
}

static ComputeDispatchItem blit_item(const NativeCompiledKernel &kernel, uint64_t size) {
    ComputeDispatchItem item;
    item.hasPrebuiltKernel = true;
    item.prebuiltKernel = kernel;
    item.local[0] = 64u;
    item.groups[0] = gm_native_compute_blit_groups_x(size);
    return item;
}

/* The SDMA engine cannot wait for the others on the GPU, so changing between them stalls the CPU.
 * Buffer copies and fills only stay on it when the queue does nothing else, or when they are
 * small; the rest become dispatches of the neighbouring compute work. Then splits what does not
 * fit into one IB. */
static NSError *plan_compute_batches(GarnetDeviceCore &core, const QueueEngineState &state,
                                     std::vector<ExecBatch> &work) {
    static const auto kEnvBlitCfg = gm_native_compute_blit_config_from_env(
        std::getenv("GARNET_NATIVE_COMPUTE_BLIT"),
        std::getenv("GARNET_NATIVE_COMPUTE_BLIT_MIN_BYTES"));
    auto cfg = kEnvBlitCfg;
    bool mixed = state.last_compute_seq || state.last_gfx_seq || state.last_gfx_tl_val;
    for (const auto &b : work)
        mixed |= b.kind == ExecBatchKind::Compute || b.kind == ExecBatchKind::RenderPass;
    if (mixed) cfg.min_bytes = 0ull;

    const auto kernel = [&](bool fill, std::string &err) {
        std::lock_guard<std::mutex> lock(core.runnerMutex);
        return ensure_meta_buffer_blit_kernel_locked(core, fill, err);
    };
    const auto range = [](GarnetNativeBuffer *buf, uint64_t va, uint64_t size, uint32_t access) {
        const uint64_t base = buf && [buf gmBaseGpuVA] <= va ? [buf gmBaseGpuVA] : va;
        return gm_native_bo_access_t{base, va - base, size, access};
    };
    std::vector<ExecBatch> out;
    out.reserve(work.size());
    for (auto &batch : work) {
        if (batch.kind == ExecBatchKind::Compute) {
            append_compute_items(out, std::move(batch.dispatches));
            continue;
        }
        const bool copy = batch.kind == ExecBatchKind::BlitCopy;
        if (!copy && batch.kind != ExecBatchKind::BlitFill) {
            out.push_back(std::move(batch));
            continue;
        }
        const size_t count = copy ? batch.copies.size() : batch.fills.size();
        const auto compute = [&](size_t i) {
            return copy ? batch.copies[i].sparse ||
                              gm_native_blit_use_compute_copy(&cfg, batch.copies[i].srcVA, batch.copies[i].dstVA,
                                                              batch.copies[i].size)
                        : batch.fills[i].sparse ||
                              gm_native_blit_use_compute_fill(&cfg, batch.fills[i].dstVA, batch.fills[i].size);
        };
        for (size_t first = 0u, end; first < count; first = end) {
            const bool dispatch = compute(first);
            for (end = first + 1u; end < count && compute(end) == dispatch;) ++end;
            if (!dispatch) {
                auto &rest = out.emplace_back();
                rest.kind = batch.kind;
                if (copy) rest.copies.assign(batch.copies.begin() + first, batch.copies.begin() + end);
                else rest.fills.assign(batch.fills.begin() + first, batch.fills.begin() + end);
                continue;
            }
            std::string err;
            const NativeCompiledKernel *k = kernel(!copy, err);
            if (!k) return make_native_objc_error(4, [NSString stringWithUTF8String:err.c_str()]);
            std::vector<ComputeDispatchItem> items;
            items.reserve(end - first);
            for (size_t i = first; i < end; ++i) {
                if (copy) {
                    const auto &c = batch.copies[i];
                    auto &item = items.emplace_back(blit_item(*k, c.size));
                    item.rawUserSgprs = 6u;
                    gm_native_compute_blit_pack_copy_sgprs(c.srcVA, c.dstVA, c.size, item.rawUserData);
                    item.bufferRanges = {range(c.srcBuf, c.srcVA, c.size, GM_NATIVE_HAZARD_ACCESS_READ),
                                         range(c.dstBuf, c.dstVA, c.size, GM_NATIVE_HAZARD_ACCESS_WRITE)};
                    if (c.srcBuf) item.retainedBuffers.push_back(c.srcBuf);
                    if (c.dstBuf) item.retainedBuffers.push_back(c.dstBuf);
                } else {
                    const auto &f = batch.fills[i];
                    auto &item = items.emplace_back(blit_item(*k, f.size));
                    item.rawUserSgprs = 5u;
                    gm_native_compute_blit_pack_fill_sgprs(f.dstVA, f.size, f.value, item.rawUserData);
                    item.bufferRanges = {range(f.dstBuf, f.dstVA, f.size, GM_NATIVE_HAZARD_ACCESS_WRITE)};
                    if (f.dstBuf) item.retainedBuffers.push_back(f.dstBuf);
                }
            }
            append_compute_items(out, std::move(items));
        }
    }

    work.clear();
    bool sampled = false;
    for (auto &batch : out) {
        /* Timestamps are written by a compute IB, an empty one if there is none next to them. */
        const bool sample = batch.kind == ExecBatchKind::SampleTimestamp;
        if (sample && !batch.tsDstGpuVA) continue;
        if (sampled && !sample && batch.kind != ExecBatchKind::Compute)
            work.emplace_back().kind = ExecBatchKind::Compute;
        sampled = sample && (sampled || work.empty() || work.back().kind != ExecBatchKind::Compute);
        size_t regions = 0u, first = 0u;
        auto &items = batch.dispatches;
        const auto split = [&](size_t end) {
            auto &part = work.emplace_back();
            part.kind = ExecBatchKind::Compute;
            std::move(items.begin() + first, items.begin() + end, std::back_inserter(part.dispatches));
            first = end;
            regions = 0u;
        };
        for (size_t i = 0u; i < items.size(); ++i) {
            const size_t cost = items[i].useDispatchThreads || items[i].indirectThreads ? 8u : 1u;
            if (regions + cost > kMaxRegionsPerComputeIb) split(i);
            regions += cost;
        }
        if (first) split(items.size());
        else work.push_back(std::move(batch));
    }
    if (sampled) work.emplace_back().kind = ExecBatchKind::Compute;
    return nil;
}

} // namespace gm::native::mtl

/* Live command buffers, for the MTLResourceSPI completion queries. Lock order:
 * g_liveMutex before a command buffer's _stateMutex. */
static std::mutex g_liveMutex;
static std::condition_variable g_liveCV;
static std::unordered_set<const void *> g_liveCommandBuffers;

/* Views share their storage with the texture or buffer they were made from. */
static const void *gm_resource_root(id obj) {
    if ([obj isKindOfClass:GarnetNativeTensor.class]) obj = static_cast<GarnetNativeTensor *>(obj).gmBacking;
    while ([obj isKindOfClass:GarnetNativeTexture.class]) {
        GarnetNativeTexture *tex = static_cast<GarnetNativeTexture *>(obj);
        id next = tex.parentTexture ?: tex.buffer;
        if (!next) break;
        obj = next;
    }
    return (__bridge const void *)obj;
}

/* -------------------------------------------------------------------------
 * GarnetNativeCommandQueue
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeCommandQueue {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    dispatch_queue_t _execQueue;
    dispatch_queue_t _retireQueue;
    NSUInteger _maxCount;
    std::mutex _seqMutex;
    uint64_t _lastComputeSeq;
    uint64_t _lastSdmaSeq;
    uint64_t _lastGfxSeq;
    uint64_t _lastGfxCompSeq;
    uint64_t _lastComputeTlVal;
    uint64_t _lastSdmaTlVal;
    uint64_t _lastGfxTlVal;
    uint64_t _nextTlVal;
    gm::native::NativeTimelineEvent _queueTimeline;
    bool _queueTimelineInitAttempted;
    bool _queueTimelineReady;
    std::atomic<uint64_t> _inFlightCount;
    gm::native::CommitAndHoldBatcher _holdBatcher;
    std::unordered_map<uint64_t, GarnetNativeCommandBuffer *> _heldCBs;
    uint64_t _nextHoldCbId;
    dispatch_source_t _holdTimer;
    NSMutableSet<GarnetNativeResidencySet *> *_residencySets;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
       maxCommandBufferCount:(NSUInteger)maxCount {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _maxCount = maxCount;
    _lastComputeSeq = 0ull;
    _lastSdmaSeq = 0ull;
    _lastGfxSeq = 0ull;
    _lastGfxCompSeq = 0ull;
    _lastComputeTlVal = 0ull;
    _lastSdmaTlVal = 0ull;
    _lastGfxTlVal = 0ull;
    _nextTlVal = 1ull;
    _queueTimelineInitAttempted = false;
    _queueTimelineReady = false;
    _inFlightCount.store(0ull, std::memory_order_relaxed);
    _nextHoldCbId = 1ull;
    _holdTimer = nil;
    _residencySets = [NSMutableSet set];
    const qos_class_t queueQos = gm::native::mtl::is_current_process_window_server()
                                     ? QOS_CLASS_USER_INTERACTIVE
                                     : QOS_CLASS_USER_INITIATED;
    dispatch_queue_attr_t execAttr =
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, queueQos, 0);
    _execQueue = dispatch_queue_create("org.garnet.metal.native.queue", execAttr);
    dispatch_queue_attr_t retireAttr =
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, queueQos, 0);
    _retireQueue = dispatch_queue_create("org.garnet.metal.native.retire", retireAttr);
    gm::native::mtl::track_queue(self);
    return self;
}

- (void)gmFlushHeldLocked {
    if (_holdTimer) {
        dispatch_source_cancel(_holdTimer);
        _holdTimer = nil;
    }
    const std::vector<uint64_t> ids = _holdBatcher.flush_all();
    if (ids.empty()) {
        return;
    }
    dispatch_queue_t execQ = _execQueue;
    for (uint64_t id : ids) {
        auto it = _heldCBs.find(id);
        if (it != _heldCBs.end()) {
            GarnetNativeCommandBuffer *cb = it->second;
            _heldCBs.erase(it);
            [cb gmSetHoldId:0ull];
            if (execQ) {
                [cb gmEnqueueOnExecQueue:execQ];
            }
        }
    }
    _heldCBs.clear();
}

- (void)dealloc {
    /* Pass _execQueue directly under _seqMutex so ARC never resurrects dying self. */
    std::lock_guard<std::mutex> lock(_seqMutex);
    [self gmFlushHeldLocked];
    _queueTimeline.destroy();
    _queueTimelineReady = false;
}

- (BOOL)gmHasWorkInFlight {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return (_inFlightCount.load(std::memory_order_acquire) != 0ull || !_heldCBs.empty()) ? YES : NO;
}

- (void)gmBeginInFlightCB {
    _inFlightCount.fetch_add(1ull, std::memory_order_acq_rel);
}

- (void)gmEndInFlightCB {
    const uint64_t prev = _inFlightCount.fetch_sub(1ull, std::memory_order_acq_rel);
    (void)prev;
}

- (BOOL)gmTryHoldCommandBuffer:(GarnetNativeCommandBuffer *)cb
                         input:(const gm::native::CommitAndHoldInput &)input {
    if (!cb) {
        return NO;
    }
    const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    std::lock_guard<std::mutex> lock(_seqMutex);
    const auto cplan = gm::native::plan_commit_and_hold_coalesce(
        input, static_cast<uint32_t>(_holdBatcher.held_count()));
    if (!cplan.can_hold) {
        return NO;
    }
    const uint64_t cbId = _nextHoldCbId++;
    if (!_holdBatcher.try_hold(cbId, input, nowNs)) {
        return NO;
    }
    _heldCBs[cbId] = cb;
    [cb gmSetHoldId:cbId];
    if (!_holdTimer) {
        dispatch_source_t timer =
            dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _execQueue);
        if (timer) {
            __weak GarnetNativeCommandQueue *weakSelf = self;
            dispatch_source_set_timer(
                timer,
                dispatch_time(DISPATCH_TIME_NOW,
                              static_cast<int64_t>(gm::native::kHeldCbFlushTimeoutNs)),
                DISPATCH_TIME_FOREVER,
                0ull);
            dispatch_source_set_event_handler(timer, ^{
                GarnetNativeCommandQueue *strongQ = weakSelf;
                if (strongQ) {
                    [strongQ gmFlushHeldCommandBuffers];
                }
            });
            _holdTimer = timer;
            dispatch_resume(timer);
        }
    }
    return YES;
}

- (void)gmFlushHeldCommandBuffers {
    [self gmFlushAndEnqueueImmediate:nil];
}

- (void)gmFlushAndEnqueueImmediate:(nullable GarnetNativeCommandBuffer *)cb {
    /* Hold _seqMutex across flush + enqueue (lock order: _seqMutex -> _stateMutex;
     * dispatch_async to serial _execQueue is non-blocking) so concurrent commits
     * can never interleave ahead of flushed held CBs. */
    std::lock_guard<std::mutex> lock(_seqMutex);
    [self gmFlushHeldLocked];
    if (cb && _execQueue) {
        [cb gmEnqueueOnExecQueue:_execQueue];
    }
}

- (void)gmFlushHeldIfContains:(uint64_t)cbId {
    if (cbId != 0ull &&
        gm::native::commit_and_hold_should_flush_on_query(_holdBatcher.is_held(cbId))) {
        [self gmFlushHeldCommandBuffers];
    }
}

- (nullable id)commandBuffer {
    if (!_core) {
        return nil;
    }
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    GarnetNativeCommandBuffer *buffer = [[GarnetNativeCommandBuffer alloc] initWithCore:_core device:dev queue:self];
    [buffer gmSetLogState:_logState];
    return buffer;
}

- (nullable id)commandBufferWithUnretainedReferences {
    /* Retain safely under ARC to avoid dangling GPU references. */
    return [self commandBuffer];
}

- (dispatch_queue_t)gmExecQueue {
    return _execQueue;
}

- (dispatch_queue_t)gmRetireQueue {
    return _retireQueue;
}

- (uint64_t)gmLastComputeSeq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return _lastComputeSeq;
}

- (void)gmSetLastComputeSeq:(uint64_t)seq {
    [self gmSetLastComputeSeq:seq tlVal:0ull];
}

- (void)gmSetLastComputeSeq:(uint64_t)seq tlVal:(uint64_t)tlVal {
    std::lock_guard<std::mutex> lock(_seqMutex);
    _lastComputeSeq = seq;
    _lastComputeTlVal = tlVal;
    if (_core) gm::native::advance_atomic_tagged_seqno(_core->lastSubmittedComputeSeq, seq);
}

- (uint64_t)gmLastSdmaSeq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return _lastSdmaSeq;
}

- (void)gmSetLastSdmaSeq:(uint64_t)seq {
    [self gmSetLastSdmaSeq:seq tlVal:0ull];
}

- (void)gmSetLastSdmaSeq:(uint64_t)seq tlVal:(uint64_t)tlVal {
    std::lock_guard<std::mutex> lock(_seqMutex);
    _lastSdmaSeq = seq;
    _lastSdmaTlVal = tlVal;
    if (_core) gm::native::advance_atomic_tagged_seqno(_core->lastSubmittedSdmaSeq, seq);
}

- (uint64_t)gmLastGfxSeq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return _lastGfxSeq;
}

- (uint64_t)gmLastGfxCompSeq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return _lastGfxCompSeq;
}

- (void)gmSetLastGfxSeq:(uint64_t)seq compSeq:(uint64_t)compSeq tlVal:(uint64_t)tlVal {
    std::lock_guard<std::mutex> lock(_seqMutex);
    _lastGfxSeq = seq;
    _lastGfxCompSeq = compSeq;
    _lastGfxTlVal = tlVal;
    if (_core) {
        gm::native::advance_atomic_tagged_seqno(_core->lastSubmittedGfxSeq, seq);
        gm::native::advance_atomic_tagged_seqno(_core->lastSubmittedGfxCompSeq, compSeq);
    }
}

- (gm::native::QueueEngineState)gmEngineStateSnapshot {
    std::lock_guard<std::mutex> lock(_seqMutex);
    gm::native::QueueEngineState st{};
    st.last_compute_seq = _lastComputeSeq;
    st.last_sdma_seq = _lastSdmaSeq;
    st.last_gfx_seq = _lastGfxSeq;
    st.last_gfx_comp_seq = _lastGfxCompSeq;
    st.last_compute_tl_val = _lastComputeTlVal;
    st.last_sdma_tl_val = _lastSdmaTlVal;
    st.last_gfx_tl_val = _lastGfxTlVal;
    return st;
}

- (void)gmClearWaitedEngines:(const gm::native::CrossEngineOrderPlan &)plan {
    std::lock_guard<std::mutex> lock(_seqMutex);
    if (plan.wait_compute_cpu && _lastComputeSeq == plan.compute_cpu_seq) {
        _lastComputeSeq = 0ull;
        _lastComputeTlVal = 0ull;
    }
    if (plan.wait_sdma_cpu && _lastSdmaSeq == plan.sdma_cpu_seq) {
        _lastSdmaSeq = 0ull;
        _lastSdmaTlVal = 0ull;
    }
    if (plan.wait_gfx_cpu && _lastGfxSeq == plan.gfx_cpu_seq &&
        _lastGfxCompSeq == plan.gfx_comp_cpu_seq) {
        _lastGfxSeq = 0ull;
        _lastGfxCompSeq = 0ull;
        _lastGfxTlVal = 0ull;
    }
}

- (nullable gm::native::NativeTimelineEvent *)gmEnsureQueueTimeline:(const gm::native::NativeTimelineBackendOps &)ops
                                                             roPage:(const gm::native::NativeTimelineRoPage * _Nullable)roPage {
    std::lock_guard<std::mutex> lock(_seqMutex);
    if (_queueTimelineReady && _queueTimeline.is_valid()) {
        if (roPage) _queueTimeline.set_ro_page(roPage);
        return &_queueTimeline;
    }
    if (_queueTimelineInitAttempted || !ops.create || !ops.submit_timeline) {
        return nullptr;
    }
    _queueTimelineInitAttempted = true;
    std::string err;
    if (_queueTimeline.create(ops, 0ull, false, err)) {
        if (roPage) _queueTimeline.set_ro_page(roPage);
        _queueTimelineReady = true;
        return &_queueTimeline;
    }
    return nullptr;
}

- (uint64_t)gmAllocQueueTimelineVal {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return _nextTlVal++;
}

- (void)addResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    gmChangeResidencySets(_residencySets, self.device, &value, 1, true);
}

- (void)addResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    gmChangeResidencySets(_residencySets, self.device, residencySets, count, true);
}

- (void)removeResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    gmChangeResidencySets(_residencySets, self.device, &value, 1, false);
}

- (void)removeResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    gmChangeResidencySets(_residencySets, self.device, residencySets, count, false);
}

- (NSArray<GarnetNativeResidencySet *> *)gmResidencySetsSnapshot {
    @synchronized (_residencySets) {
        return _residencySets.allObjects;
    }
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeCommandBuffer
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeCommandBuffer {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    std::mutex _stateMutex;
    std::condition_variable _stateCV;
    MTLCommandBufferStatus _status;
    NSError *_error;
    NSError *_encodeError;
    BOOL _committed;
    uint64_t _holdCbId;
    BOOL _retirementUnconfirmed;
    BOOL _scheduled;
    std::thread::id _schedulingThread; /* runs the scheduled handlers right now */
    BOOL _completed;
    __weak id _activeEncoder;
    std::vector<gm::native::mtl::ExecBatch> _batches;
    std::vector<gm::native::mtl::PendingDrawable> _pendingDrawables;
    std::vector<gm::native::NativeBuffer> _transientBuffers;
    std::vector<uint64_t> _transientSliceTickets;
    uint64_t _stagingSubmitGen;
    std::vector<id> _inFlightRetainedObjects;
    std::unordered_set<const void *> _pendingBuiltAS;
    BOOL _hasIoSurfaceWrite;
    std::unordered_map<const void *, uint64_t> _fenceUpdates; /* recorded here; batches retain the fences */
    std::vector<void (^)(BOOL)> _postRetireCallbacks;
    std::vector<void (^)(id)> _scheduledHandlers;
    std::vector<void (^)(id)> _completedHandlers;
    uint32_t _wmmaDispatchCount;
    NSMutableSet<GarnetNativeResidencySet *> *_residencySets;
    /* Snapshot taken at commit, when the recorded batches move to the submit queue. */
    std::unordered_set<const void *> _committedRefs;
    BOOL _opaqueRefs;
    BOOL _refsReleased;
}

/* Calls fn(root) for each recorded resource; returns true when some work (render passes,
 * external blocks) records resources this walk cannot see. Caller holds _stateMutex. */
- (bool)gmForEachRecordedResource:(void (^)(const void *root))fn {
    bool opaque = false;
    auto add = [&](id obj) {
        if (obj) fn(gm_resource_root(obj));
    };
    for (id obj : _inFlightRetainedObjects) add(obj);
    for (const auto &b : _batches) {
        if (b.kind == gm::native::mtl::ExecBatchKind::RenderPass ||
            b.kind == gm::native::mtl::ExecBatchKind::External ||
            b.kind == gm::native::mtl::ExecBatchKind::AsyncWork) {
            opaque = true;
        }
        for (const auto &d : b.dispatches) {
            for (id r : d.retainedBuffers) add(r);
            for (id r : d.textures) add(r);
            for (id r : d.writtenTextures) add(r);
        }
        for (const auto &cp : b.copies) {
            add(cp.srcBuf);
            add(cp.dstBuf);
        }
        for (const auto &f : b.fills) add(f.dstBuf);
    }
    return opaque;
}

- (BOOL)gmUsesResource:(const void *)root committedOnly:(BOOL)committedOnly {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_refsReleased) return NO;
    if (_committed) return _opaqueRefs || _committedRefs.count(root) != 0u;
    if (committedOnly) return NO;
    __block bool found = false;
    const bool opaque = [self gmForEachRecordedResource:^(const void *r) {
        if (r == root) found = true;
    }];
    return opaque || found;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                       queue:(GarnetNativeCommandQueue *)queue {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _commandQueue = queue;
    _status = MTLCommandBufferStatusNotEnqueued;
    _stagingSubmitGen = 0ull;
    {
        std::lock_guard<std::mutex> lock(g_liveMutex);
        g_liveCommandBuffers.insert((__bridge const void *)self);
    }
    return self;
}

- (void)dealloc {
    {
        std::lock_guard<std::mutex> lock(g_liveMutex);
        g_liveCommandBuffers.erase((__bridge const void *)self);
    }
    g_liveCV.notify_all();
    [self gmReleaseTransientBuffers];
}

- (void)gmReleaseTransientBuffers {
    std::vector<gm::native::NativeBuffer> toFree;
    std::vector<uint64_t> sliceTickets;
    uint64_t stagingGen = 0ull;
    std::vector<id> retained;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        toFree.swap(_transientBuffers);
        sliceTickets.swap(_transientSliceTickets);
        stagingGen = _stagingSubmitGen;
        _stagingSubmitGen = 0ull;
        retained.swap(_inFlightRetainedObjects);
    }
    if (_core && (stagingGen != 0ull || !sliceTickets.empty())) {
        std::lock_guard<std::mutex> sLock(_core->stagingMutex);
        if (stagingGen != 0ull) {
            gm::native::mtl::retire_staging_gen_locked(*_core, stagingGen);
        } else {
            for (uint64_t tid : sliceTickets) {
                _core->stagingRing.cancel_uncommitted(tid);
            }
            (void)_core->stagingRing.reclaim(_core->stagingGenTracker.watermark());
        }
    }
    if (_core) {
        gm::native::mtl::reclaim_deferred_buffers(*_core);
    }
    if (!toFree.empty() && _core) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            for (auto &bo : toFree) {
                _core->runner->free_buffer(bo);
            }
        }
    }
    /* Drop retained ObjC resource/BO/drawable/event references only after GPU completion. */
    retained.clear();
}

- (void)gmSetHoldId:(uint64_t)cbId {
    std::lock_guard<std::mutex> lock(_stateMutex);
    _holdCbId = cbId;
}

- (void)gmFlushIfHeld {
    uint64_t holdId = 0ull;
    GarnetNativeCommandQueue *queue = nil;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        holdId = _holdCbId;
    }
    if (holdId != 0ull) {
        queue = self.commandQueue;
        if (queue) {
            [queue gmFlushHeldIfContains:holdId];
        }
    }
}

- (MTLCommandBufferStatus)status {
    [self gmFlushIfHeld];
    std::lock_guard<std::mutex> lock(_stateMutex);
    return _status;
}

- (nullable NSError *)error {
    [self gmFlushIfHeld];
    std::lock_guard<std::mutex> lock(_stateMutex);
    return _error;
}

- (void)enqueue {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        _status = MTLCommandBufferStatusEnqueued;
    }
}

- (nullable id)computeCommandEncoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        _encodeError = gm::native::mtl::make_native_objc_error(
            4, _committed ? @"cannot create encoder on committed command buffer"
                          : @"another encoder is already active on command buffer");
        return nil;
    }
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    GarnetNativeComputeCommandEncoder *enc =
        [[GarnetNativeComputeCommandEncoder alloc] initWithCommandBuffer:self device:dev];
    _activeEncoder = enc;
    return enc;
}

- (nullable id)computeCommandEncoderWithDescriptor:(id)descriptor {
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    std::vector<gm::native::mtl::PassSampleRequest> startSamples;
    std::vector<gm::native::mtl::PassSampleRequest> endSamples;
    NSError *sampleErr = nil;
    if (!gm::native::mtl::extract_pass_sample_attachments(
            descriptor, dev, startSamples, endSamples, &sampleErr)) {
        [self gmRecordEncodeError:sampleErr ?: gm::native::mtl::make_native_objc_error(
            5, @"invalid compute pass sampleBufferAttachments")];
        return nil;
    }
    GarnetNativeComputeCommandEncoder *enc =
        [[GarnetNativeComputeCommandEncoder alloc] initWithCommandBuffer:self device:dev];
    if (!enc) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"failed to allocate compute command encoder")];
        return nil;
    }
    [enc gmSetEndSampleTimestamps:std::move(endSamples)];
    if ([descriptor respondsToSelector:@selector(dispatchType)])
        [enc gmSetDispatchType:[(MTLComputePassDescriptor *)descriptor dispatchType]];
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        if (!_encodeError) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"cannot create encoder on committed command buffer"
                              : @"another encoder is already active on command buffer");
        }
        return nil;
    }
    for (const auto &s : startSamples) {
        [self gmAppendSampleTimestampLocked:s.sampleBuffer
                                sampleIndex:s.sampleIndex
                                   dstGpuVA:s.dstGpuVA
                                      invL2:NO];
    }
    _activeEncoder = enc;
    return enc;
}

- (nullable id)blitCommandEncoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        _encodeError = gm::native::mtl::make_native_objc_error(
            4, _committed ? @"cannot create encoder on committed command buffer"
                          : @"another encoder is already active on command buffer");
        return nil;
    }
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    GarnetNativeBlitCommandEncoder *enc =
        [[GarnetNativeBlitCommandEncoder alloc] initWithCommandBuffer:self device:dev];
    _activeEncoder = enc;
    return enc;
}

- (nullable id)blitCommandEncoderWithDescriptor:(id)descriptor {
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    std::vector<gm::native::mtl::PassSampleRequest> startSamples;
    std::vector<gm::native::mtl::PassSampleRequest> endSamples;
    NSError *sampleErr = nil;
    if (!gm::native::mtl::extract_pass_sample_attachments(
            descriptor, dev, startSamples, endSamples, &sampleErr)) {
        [self gmRecordEncodeError:sampleErr ?: gm::native::mtl::make_native_objc_error(
            5, @"invalid blit pass sampleBufferAttachments")];
        return nil;
    }
    GarnetNativeBlitCommandEncoder *enc =
        [[GarnetNativeBlitCommandEncoder alloc] initWithCommandBuffer:self device:dev];
    if (!enc) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"failed to allocate blit command encoder")];
        return nil;
    }
    [enc gmSetEndSampleTimestamps:std::move(endSamples)];
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        if (!_encodeError) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"cannot create encoder on committed command buffer"
                              : @"another encoder is already active on command buffer");
        }
        return nil;
    }
    for (const auto &s : startSamples) {
        [self gmAppendSampleTimestampLocked:s.sampleBuffer
                                sampleIndex:s.sampleIndex
                                   dstGpuVA:s.dstGpuVA
                                      invL2:NO];
    }
    _activeEncoder = enc;
    return enc;
}

- (nullable id)renderCommandEncoderWithDescriptor:(id)descriptor {
    GarnetDevice *dev = nil;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_committed || _activeEncoder != nil) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"cannot create encoder on committed command buffer"
                              : @"another encoder is already active on command buffer");
            return nil;
        }
        dev = self.device;
        if (!dev) {
            return nil;
        }
    }
    NSError *encErr = nil;
    GarnetNativeRenderCommandEncoder *enc =
        [[GarnetNativeRenderCommandEncoder alloc] initWithCommandBuffer:self
                                                                 device:dev
                                                             descriptor:descriptor
                                                                  error:&encErr];
    if (!enc) {
        [self gmRecordEncodeError:encErr ?: gm::native::mtl::make_native_objc_error(
            5, @"failed to create render command encoder")];
        return nil;
    }
    BOOL writesIoSurface = NO;
    if (descriptor && [descriptor isKindOfClass:[MTLRenderPassDescriptor class]]) {
        MTLRenderPassDescriptor *rpd = static_cast<MTLRenderPassDescriptor *>(descriptor);
        for (NSUInteger ci = 0; ci < 8; ++ci) {
            MTLRenderPassColorAttachmentDescriptor *ca = rpd.colorAttachments[ci];
            if (!ca) continue;
            if (ca.texture && [ca.texture isKindOfClass:[GarnetNativeTexture class]] &&
                [static_cast<GarnetNativeTexture *>(ca.texture) gmHasIoSurface]) {
                writesIoSurface = YES;
                break;
            }
            if (ca.resolveTexture && [ca.resolveTexture isKindOfClass:[GarnetNativeTexture class]] &&
                [static_cast<GarnetNativeTexture *>(ca.resolveTexture) gmHasIoSurface]) {
                writesIoSurface = YES;
                break;
            }
        }
        if (!writesIoSurface && rpd.depthAttachment.texture &&
            [rpd.depthAttachment.texture isKindOfClass:[GarnetNativeTexture class]] &&
            [static_cast<GarnetNativeTexture *>(rpd.depthAttachment.texture) gmHasIoSurface]) {
            writesIoSurface = YES;
        }
        if (!writesIoSurface && rpd.stencilAttachment.texture &&
            [rpd.stencilAttachment.texture isKindOfClass:[GarnetNativeTexture class]] &&
            [static_cast<GarnetNativeTexture *>(rpd.stencilAttachment.texture) gmHasIoSurface]) {
            writesIoSurface = YES;
        }
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (writesIoSurface) {
        _hasIoSurfaceWrite = YES;
    }
    _activeEncoder = enc;
    return enc;
}

- (nullable id)accelerationStructureCommandEncoder {
    GarnetDevice *dev = nil;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_committed || _activeEncoder != nil) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"cannot create encoder on committed command buffer"
                              : @"another encoder is already active on command buffer");
            return nil;
        }
        dev = self.device;
        if (!dev) {
            return nil;
        }
    }
    GarnetNativeAccelerationStructureCommandEncoder *enc =
        [[GarnetNativeAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self
                                                                                device:dev];
    if (!enc) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"failed to create acceleration structure command encoder")];
        return nil;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        _encodeError = gm::native::mtl::make_native_objc_error(
            4, _committed ? @"cannot create encoder on committed command buffer"
                          : @"another encoder is already active on command buffer");
        return nil;
    }
    _activeEncoder = enc;
    return enc;
}

- (void)presentDrawable:(id)drawable {
    [self presentDrawable:drawable atTime:0.0];
}

- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)presentationTime {
    if (!drawable) {
        return;
    }
    [self gmFlushIfHeld];
    [self gmAppendPendingDrawable:drawable atTime:presentationTime];
}

- (void)encodeSignalEvent:(id)event value:(uint64_t)value {
    if (!event || ![event isKindOfClass:[GarnetNativeEvent class]]) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"encodeSignalEvent requires a valid GarnetNativeEvent")];
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        if (!_encodeError) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"encodeSignalEvent called on committed command buffer"
                              : @"encodeSignalEvent cannot be called while an encoder is active");
        }
        return;
    }
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::SignalEvent;
    batch.event = static_cast<GarnetNativeEvent *>(event);
    batch.syncValue = value;
    _batches.push_back(std::move(batch));
}

- (void)encodeWaitForEvent:(id)event value:(uint64_t)value {
    if (!event || ![event isKindOfClass:[GarnetNativeEvent class]]) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"encodeWaitForEvent requires a valid GarnetNativeEvent")];
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        if (!_encodeError) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"encodeWaitForEvent called on committed command buffer"
                              : @"encodeWaitForEvent cannot be called while an encoder is active");
        }
        return;
    }
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::WaitEvent;
    batch.event = static_cast<GarnetNativeEvent *>(event);
    batch.syncValue = value;
    _batches.push_back(std::move(batch));
}

- (void)encodeWaitForEvent:(id)event value:(uint64_t)value timeout:(uint32_t)timeoutMS {
    [self encodeWaitForEvent:event value:value];
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (!_batches.empty() && _batches.back().kind == gm::native::mtl::ExecBatchKind::WaitEvent &&
        _batches.back().event == event && _batches.back().syncValue == value) {
        _batches.back().waitTimeoutMS = timeoutMS;
    }
}

- (void)presentDrawable:(id)drawable afterMinimumDuration:(CFTimeInterval)duration {
    if (!drawable) {
        return;
    }
    [self gmFlushIfHeld];
    std::lock_guard<std::mutex> lock(_stateMutex);
    _pendingDrawables.push_back({drawable, 0.0, duration});
}

- (void)gmAppendSignalFence:(id)fence generation:(uint64_t)gen {
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]] || gen == 0ull) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
    _fenceUpdates[(__bridge const void *)fence] = gen;
    batch.kind = gm::native::mtl::ExecBatchKind::SignalFence;
    batch.fence = static_cast<GarnetNativeFence *>(fence);
    batch.syncValue = gen;
    _batches.push_back(std::move(batch));
}

- (void)gmAppendWaitFence:(id)fence generation:(uint64_t)gen {
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]] || gen == 0ull) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    /* The update is in this command buffer, so an ordinary barrier orders the two. */
    const auto updated = _fenceUpdates.find((__bridge const void *)fence);
    if (updated != _fenceUpdates.end() && updated->second >= gen) {
        _batches.back().barrierAtEnd = true;
        return;
    }
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::WaitFence;
    batch.fence = static_cast<GarnetNativeFence *>(fence);
    batch.syncValue = gen;
    _batches.push_back(std::move(batch));
}

- (void)gmAppendSampleTimestampLocked:(id)sampleBuffer
                          sampleIndex:(NSUInteger)sampleIndex
                             dstGpuVA:(uint64_t)dstGpuVA
                                invL2:(BOOL)invL2 {
    /* Caller holds _stateMutex. */
    if (_committed || dstGpuVA == 0ull ||
        (sampleBuffer && ![sampleBuffer isKindOfClass:[GarnetNativeCounterSampleBuffer class]])) {
        return;
    }
    if (sampleBuffer) _inFlightRetainedObjects.push_back(sampleBuffer);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::SampleTimestamp;
    batch.counterBuffer = static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer);
    batch.sampleIndex = sampleIndex;
    batch.tsDstGpuVA = dstGpuVA;
    batch.tsInvL2 = (invL2 ? true : false);
    _batches.push_back(std::move(batch));
}

- (void)gmAppendSampleTimestamp:(id)sampleBuffer
                    sampleIndex:(NSUInteger)sampleIndex
                       dstGpuVA:(uint64_t)dstGpuVA
                          invL2:(BOOL)invL2 {
    std::lock_guard<std::mutex> lock(_stateMutex);
    [self gmAppendSampleTimestampLocked:sampleBuffer
                            sampleIndex:sampleIndex
                               dstGpuVA:dstGpuVA
                                  invL2:invL2];
}

- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore {
    return _core;
}

- (BOOL)gmHasEncodedWaits {
    std::lock_guard<std::mutex> lock(_stateMutex);
    return std::any_of(_batches.begin(), _batches.end(), [](const auto &b) {
        return b.kind == gm::native::mtl::ExecBatchKind::WaitEvent;
    });
}

- (void)gmAppendExternalBatch:(NSError * _Nullable (^)(void))block {
    if (!block) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::External;
    batch.externalBlock = [block copy];
    _batches.push_back(std::move(batch));
}

- (void)gmAppendRenderPassBatch:(NSError * _Nullable (^)(const gm::native::mtl::RenderPassSubmitCtx &,
                                                           gm::native::mtl::RenderPassSubmitOut &))block
                   hasTaskDraws:(BOOL)hasTaskDraws {
    [self gmAppendRenderPassBatch:block hasTaskDraws:hasTaskDraws writesIoAccelVram:NO];
}

- (void)gmAppendRenderPassBatch:(NSError * _Nullable (^)(const gm::native::mtl::RenderPassSubmitCtx &,
                                                           gm::native::mtl::RenderPassSubmitOut &))block
                   hasTaskDraws:(BOOL)hasTaskDraws
              writesIoAccelVram:(BOOL)writesIoAccelVram {
    if (!block) return;
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::RenderPass;
    batch.renderBlock = [block copy];
    batch.renderHasTaskDraws = (hasTaskDraws != NO);
    batch.renderWritesIoAccelVram = (writesIoAccelVram != NO);
    _batches.push_back(std::move(batch));
}

- (void)gmAppendComputeWorkBatch:(NSError * _Nullable (^)(gm::native::mtl::RenderPassSubmitOut &))block
                        surfaces:(const std::vector<std::pair<GarnetNativeTexture *, bool>> &)surfaces {
    if (!block) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::AsyncWork;
    batch.asyncWorkBlock = [block copy];
    batch.onComputeRing = true;
    batch.surfaces = surfaces;
    for (const auto &s : surfaces) {
        if (s.second && s.first && [s.first gmHasIoSurface]) {
            _hasIoSurfaceWrite = YES;
            break;
        }
    }
    _batches.push_back(std::move(batch));
}

- (void)gmAppendAsyncWorkBatch:(NSError * _Nullable (^)(gm::native::mtl::RenderPassSubmitOut &))block {
    if (!block) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::AsyncWork;
    batch.asyncWorkBlock = [block copy];
    _batches.push_back(std::move(batch));
}

- (void)gmFireScheduledHandlers {
    std::vector<void (^)(id)> handlers;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _scheduled = YES;
        if (_status == MTLCommandBufferStatusCommitted || _status == MTLCommandBufferStatusEnqueued) {
            _status = MTLCommandBufferStatusScheduled;
        }
        handlers.swap(_scheduledHandlers);
        if (!handlers.empty()) _schedulingThread = std::this_thread::get_id();
    }
    for (auto &fn : handlers) {
        if (fn) {
            fn(self);
        }
    }
    if (!handlers.empty()) {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _schedulingThread = {};
    }
    _stateCV.notify_all();
}

- (void)gmRunPostRetireCallbacks:(BOOL)confirmed {
    std::vector<void (^)(BOOL)> cbs;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        cbs.swap(_postRetireCallbacks);
    }
    for (auto &fn : cbs) {
        if (fn) {
            fn(confirmed);
        }
    }
}

- (void)gmAppendPendingDrawable:(id)drawable atTime:(CFTimeInterval)presentationTime {
    std::lock_guard<std::mutex> lock(_stateMutex);
    _pendingDrawables.push_back({drawable, presentationTime});
}

- (BOOL)gmAllocateTransientBytes:(const void *)bytes
                          length:(uint64_t)length
                        outGpuVA:(uint64_t &)outVA
                           error:(NSError * _Nullable * _Nullable)error {
    return [self gmAllocateTransientBytes:bytes
                                   length:length
                                 outGpuVA:outVA
                                outCpuPtr:nullptr
                                    error:error];
}

- (BOOL)gmAllocateTransientBytes:(const void *)bytes
                          length:(uint64_t)length
                        outGpuVA:(uint64_t &)outVA
                       outCpuPtr:(const void * _Nullable * _Nullable)outCpuPtr
                           error:(NSError * _Nullable * _Nullable)error {
    outVA = 0ull;
    if (outCpuPtr) *outCpuPtr = nullptr;
    if (!bytes || length == 0ull) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"setBytes staging requires non-empty bytes");
        }
        return NO;
    }
    if (!_core) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"device core is null");
        }
        return NO;
    }

    /* Fast-path: sub-allocate a 256B-aligned slice from the bounded chunked staging ring,
     * flushed once per CB submit boundary and reclaimed via O(1) CB generation watermark. */
    if (length <= gm::native::mtl::kStagingRingMaxSliceBytes) {
        std::lock_guard<std::mutex> sLock(_core->stagingMutex);
        if (gm::native::mtl::ensure_staging_chunk(*_core)) {
            gm::native::NativeChunkedStagingRing::ChunkSlice slice{};
            const uint64_t watermark = _core->stagingGenTracker.watermark();
            if (!_core->stagingRing.try_alloc(length, watermark, slice)) {
                if (gm::native::mtl::grow_staging_chunk(*_core)) {
                    (void)_core->stagingRing.try_alloc(length, watermark, slice);
                }
            }
            if (slice.ticket_id != 0ull && slice.chunk_index < _core->stagingChunkBOs.size()) {
                const auto &chunkBO = _core->stagingChunkBOs[slice.chunk_index];
                auto *dst = static_cast<uint8_t *>(chunkBO.cpu) + slice.offset;
                std::memcpy(dst, bytes, static_cast<size_t>(length));
                outVA = chunkBO.gpu_va + slice.offset;
                if (outCpuPtr) *outCpuPtr = dst;
                std::lock_guard<std::mutex> lock(_stateMutex);
                _transientSliceTickets.push_back(slice.ticket_id);
                return YES;
            }
        }
    }

    /* Overflow fallback: standalone BO retained until gmFinishWithError: after GPU completion. */
    gm::native::NativeBuffer bo = {};
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return NO;
        }
        if (!_core->runner->alloc_buffer(length, false, bo, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"setBytes staging alloc failed: %s", err.c_str()]);
            }
            return NO;
        }
    }
    if (!bo.cpu) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(bo);
        }
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(4, @"setBytes staging buffer not mapped");
        }
        return NO;
    }
    std::memcpy(bo.cpu, bytes, static_cast<size_t>(length));
    outVA = bo.gpu_va;
    if (outCpuPtr) *outCpuPtr = bo.cpu;

    std::lock_guard<std::mutex> lock(_stateMutex);
    _transientBuffers.push_back(bo);
    return YES;
}

- (BOOL)gmRetainResidencySnapshot:(NSArray *)snapshot {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed) return NO;
    _inFlightRetainedObjects.push_back(snapshot);
    return YES;
}

- (void)gmRecordEncodeError:(NSError *)error {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (!_encodeError) {
        _encodeError = error;
    }
}

- (void)gmRetainInFlight:(id)obj {
    if (!obj) return;
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (!_committed) {
        _inFlightRetainedObjects.push_back(obj);
    }
}

- (void)gmMarkPendingBuildAS:(id)as {
    if (!as) return;
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (!_committed) {
        _pendingBuiltAS.insert((__bridge const void *)as);
    }
}

- (BOOL)gmHasPendingBuildAS:(id)as {
    if (!as) return NO;
    std::lock_guard<std::mutex> lock(_stateMutex);
    return _pendingBuiltAS.find((__bridge const void *)as) != _pendingBuiltAS.end();
}

- (BOOL)gmHasStagedIoSurfaceWrite {
    std::lock_guard<std::mutex> lock(_stateMutex);
    return _hasIoSurfaceWrite;
}

- (void)gmMarkIoSurfaceWrite {
    std::lock_guard<std::mutex> lock(_stateMutex);
    _hasIoSurfaceWrite = YES;
}

/* Orders later work after earlier work on the GPU, without a CPU wait. Batches are ordered at submit:
 * each IB begins with a full flush, and engines wait for each other. Only work that would join
 * the last batch needs a mark. */
- (void)gmAppendBarrier {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (!_batches.empty()) _batches.back().barrierAtEnd = true;
}

- (void)gmAppendComputeDispatch:(gm::native::mtl::ComputeDispatchItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    /* Fence updates between two encoders do not split the IB; they just happen at its end. */
    size_t last = _batches.size();
    bool barrier = false;
    while (last && _batches[last - 1u].kind == gm::native::mtl::ExecBatchKind::SignalFence)
        barrier |= _batches[--last].barrierAtEnd;
    if (!last || _batches[last - 1u].kind != gm::native::mtl::ExecBatchKind::Compute) {
        _batches.emplace_back().kind = gm::native::mtl::ExecBatchKind::Compute;
        last = _batches.size();
        barrier = false;
    }
    auto &batch = _batches[last - 1u];
    item.barrierBefore = barrier || batch.barrierAtEnd;
    for (size_t b = last - 1u; b < _batches.size(); ++b) _batches[b].barrierAtEnd = false;
    batch.dispatches.push_back(std::move(item));
}

- (void)gmAppendBlitCopy:(gm::native::mtl::BlitCopyItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().barrierAtEnd ||
        _batches.back().kind != gm::native::mtl::ExecBatchKind::BlitCopy) {
        gm::native::mtl::ExecBatch batch;
        batch.kind = gm::native::mtl::ExecBatchKind::BlitCopy;
        _batches.push_back(std::move(batch));
    }
    _batches.back().copies.push_back(std::move(item));
}

- (void)gmAppendBlitFill:(gm::native::mtl::BlitFillItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().barrierAtEnd ||
        _batches.back().kind != gm::native::mtl::ExecBatchKind::BlitFill) {
        gm::native::mtl::ExecBatch batch;
        batch.kind = gm::native::mtl::ExecBatchKind::BlitFill;
        _batches.push_back(std::move(batch));
    }
    _batches.back().fills.push_back(std::move(item));
}

- (BOOL)gmIsEncoderActive:(id)encoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    return (_activeEncoder == encoder);
}

- (void)gmEndActiveEncoder:(id)encoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_activeEncoder == encoder) {
        _activeEncoder = nil;
    }
}

- (void)gmAppendPrebuiltKernelDispatch:(const gm::native::NativeCompiledKernel &)kernel
                                 local:(const uint32_t *)local
                                groups:(const uint32_t *)groups
                             bufferVAs:(const std::vector<uint64_t> &)bufferVAs
                           bindingRefs:(const std::vector<gm::native::mtl::BindingRef> &)refs
                       retainedBuffers:(const std::vector<GarnetNativeBuffer *> &)retained
                              usedWmma:(BOOL)usedWmma {
    gm::native::mtl::ComputeDispatchItem item;
    item.hasPrebuiltKernel = true;
    item.prebuiltKernel = kernel;
    item.local[0] = local[0];
    item.local[1] = local[1];
    item.local[2] = local[2];
    item.groups[0] = groups[0];
    item.groups[1] = groups[1];
    item.groups[2] = groups[2];
    item.bufferVAs = bufferVAs;
    item.bindingRefs = refs;
    item.bufferRanges.reserve(refs.size());
    for (size_t ri = 0; ri < refs.size(); ++ri) {
        const auto &ref = refs[ri];
        if (ref.bo_id == 0ull) continue;
        const uint64_t rLen = ref.length ? ref.length : 1ull;
        /* MLX WMMA binding contract (encoders.mm / mtl4.mm): refs[0]=A, refs[1]=B,
         * refs[2]=C output (read/write), refs[3]=optional bias (read-only). */
        const uint32_t flags = (usedWmma && ri != 2u)
                                   ? GM_NATIVE_HAZARD_ACCESS_READ
                                   : (GM_NATIVE_HAZARD_ACCESS_READ | GM_NATIVE_HAZARD_ACCESS_WRITE);
        item.bufferRanges.push_back({ref.bo_id, ref.offset, rLen, flags});
    }
    item.retainedBuffers = retained;
    if (usedWmma) {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _wmmaDispatchCount += 1u;
    }
    [self gmAppendComputeDispatch:std::move(item)];
}

- (uint32_t)gmWmmaDispatchCount {
    std::lock_guard<std::mutex> lock(_stateMutex);
    return _wmmaDispatchCount;
}

- (void)gmMoveToQueue:(GarnetNativeCommandQueue *)queue {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (!_committed) _commandQueue = queue;
}

- (void)gmMarkRetirementUnconfirmed {
    _retirementUnconfirmed = YES;
}

- (void)gmFinishWithError:(nullable NSError *)err {
    std::vector<gm::native::mtl::PendingDrawable> drawables;
    std::vector<gm::native::mtl::ExecBatch> leftover;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _error = err;
        _status = err ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
        const double now = CACurrentMediaTime();
        if (_gpuStartTime.load() == 0.0) _gpuStartTime.store(now);
        _gpuEndTime.store(std::max(now, _gpuStartTime.load()));
        leftover.swap(_batches);
        drawables.swap(_pendingDrawables);
    }

    /* Post-retire hooks (IOSurface write-back, async arena lease recycle/quarantine) run after
     * gmWaitTickets: and before any scheduled handler still pending, presentation or release. */
    [self gmRunPostRetireCallbacks:(!_retirementUnconfirmed)];

    /* Written IOSurfaces hold the frame now: waitUntilScheduled returns here, without waiting for
     * the client's completion queue. */
    [self gmFireScheduledHandlers];

    if (err) {
        NSString *reason = err.localizedDescription ?: @"command buffer failed";
        for (const auto &b : leftover) {
            if (b.kind == gm::native::mtl::ExecBatchKind::SignalEvent && b.event) {
                [b.event gmPoisonWithReason:reason];
            } else if (b.kind == gm::native::mtl::ExecBatchKind::SignalFence && b.fence) {
                [b.fence gmPoisonWithReason:reason];
            }
        }
    }

    /* Present drawables (including IOSurface sync + presentedHandlers) strictly AFTER
     * GPU completion and BEFORE releasing retained resources or waking waitUntilCompleted
     * so callers see synced IOSurface bytes and presented state (render invariant). */
    if (!err) {
        for (const auto &pd : drawables) {
            if (!pd.drawable) continue;
            if ([pd.drawable isKindOfClass:[GarnetNativeDrawable class]]) {
                GarnetNativeDrawable *gd = static_cast<GarnetNativeDrawable *>(pd.drawable);
                if (pd.minimumDuration > 0.0) {
                    [gd presentAfterMinimumDuration:pd.minimumDuration];
                } else {
                    [gd gmCompletePresentAtTime:(pd.presentTime > 0.0) ? pd.presentTime : CACurrentMediaTime()];
                }
            } else if ([pd.drawable respondsToSelector:@selector(present)]) {
                [pd.drawable present];
            }
        }
    }

    if (!_retirementUnconfirmed) {
        {
            std::lock_guard<std::mutex> lock(_stateMutex);
            _refsReleased = YES;
            _committedRefs.clear();
        }
        { std::lock_guard<std::mutex> lock(g_liveMutex); }
        g_liveCV.notify_all();
    }

    /* Release transient BOs, staging ring slices, and retained ObjC resources only
     * strictly AFTER GPU completion and drawable presentation. */
    if (_retirementUnconfirmed) {
        // Completion was not proven. Keep this command's BOs, images, and
        // staging generation alive instead of returning live addresses for reuse.
        (void)CFBridgingRetain(self);
    } else {
        [self gmReleaseTransientBuffers];
    }

    /* -setCompletionQueue: moves completion callbacks off the retirement FIFO. */
    GarnetNativeCommandQueue *queue = self.commandQueue;
    dispatch_queue_t callbacks = queue ? queue->_completionQueue : nil;
    if (callbacks) {
        dispatch_async(callbacks, ^{ [self gmRunCompletionHandlers]; });
    } else {
        [self gmRunCompletionHandlers];
    }
}

- (void)gmRunCompletionHandlers {
    std::vector<void (^)(id)> handlers;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        handlers.swap(_completedHandlers);
    }
    for (auto &fn : handlers) {
        if (fn) {
            fn(self);
        }
    }

    std::vector<void (^)(id)> lateHandlers;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _completed = YES;
        lateHandlers.swap(_completedHandlers);
    }
    _stateCV.notify_all();

    for (auto &fn : lateHandlers) {
        if (fn) {
            fn(self);
        }
    }
}

- (NSError * _Nullable)gmWaitTickets:(const std::vector<gm::native::PendingGpuTicket> &)tickets
                           timeoutNS:(uint64_t)timeoutNS {
    if (tickets.empty()) return nil;
    if (!_core) {
        _retirementUnconfirmed = YES;
        return gm::native::mtl::make_native_objc_error(4, @"device core unavailable while retiring GPU work");
    }
    for (const auto &t : tickets) {
        std::string werr;
        if (t.engine == gm::native::PendingGpuEngine::Gfx) {
            /* Fetch gfxRunner pointer briefly and release gfxMutex BEFORE waiting so
             * pipelined render submissions never deadlock on an in-flight wait_seqno. */
            gm::native::NativeGfxRunner *gfx = nullptr;
            {
                std::lock_guard<std::mutex> gLock(_core->gfxMutex);
                gfx = _core->gfxRunner.get();
            }
            if (!gfx) {
                _retirementUnconfirmed = YES;
                return gm::native::mtl::make_native_objc_error(4, @"GFX runner unavailable while retiring GPU work");
            }
            bool ok = true;
            if (t.seqno != 0ull) {
                ok = gfx->wait_seqno(t.seqno, timeoutNS, werr);
            }
            if (ok && t.comp_seqno != 0ull) {
                ok = gfx->wait_comp_seqno(t.comp_seqno, timeoutNS, werr);
            }
            if (!ok) {
                _retirementUnconfirmed = YES;
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"async GFX wait failed: %s", werr.c_str()]);
            }
            continue;
        }
        if (!_core->runner) {
            _retirementUnconfirmed = YES;
            return gm::native::mtl::make_native_objc_error(4, @"runner unavailable while retiring GPU work");
        }
        /* Never hold _core->runnerMutex across GPU waits so pipelined submits cannot deadlock. */
        const bool isSdma = (t.engine == gm::native::PendingGpuEngine::Sdma);
        const bool ok = isSdma ? _core->runner->wait_sdma_seqno(t.seqno, timeoutNS, werr)
                               : _core->runner->wait_seqno(t.seqno, timeoutNS, werr);
        if (!ok) {
            _retirementUnconfirmed = YES;
            return gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"async %s wait failed: %s",
                                              isSdma ? "SDMA" : "compute", werr.c_str()]);
        }
    }
    gm::native::mtl::reclaim_deferred_buffers(*_core);
    return nil;
}

- (void)gmFinalizeCompletionSignals:(const gm::native::mtl::PendingAsyncCompletion &)pending
                              error:(nullable NSError *)err {
    if (err) {
        NSString *reason = err.localizedDescription ?: @"command buffer failed";
        for (GarnetNativeTexture *tex : pending.iosurfaceWriteSyncTextures) [tex gmAbandonIoSurfaceWrite];
        for (GarnetNativeTexture *tex : pending.repitchedWriteSyncTextures) [tex gmAbandonRepitchWrite];
        for (GarnetNativeEvent *ev : pending.kernelSignaledEvents) {
            if (ev) [ev gmPoisonWithReason:reason];
        }
        for (const auto &p : pending.hostSignalEvents) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        for (const auto &p : pending.hostSignalFences) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        return;
    }
    /* Publish IOSurface contents before any signal: a listener may read them at once. */
    for (GarnetNativeTexture *tex : pending.iosurfaceWriteSyncTextures) {
        if (tex) (void)[tex gmSyncToIoSurfaceWithError:nil];
    }
    for (GarnetNativeTexture *tex : pending.repitchedWriteSyncTextures) {
        if (tex) [tex gmSyncToParentBuffer];
    }
    for (GarnetNativeEvent *ev : pending.kernelSignaledEvents) {
        if (ev) [ev gmSyncFromKernelTimelineLive:YES];
    }
    for (const auto &p : pending.hostSignalEvents) {
        if (p.first) (void)[p.first gmSignalValue:p.second error:nil];
    }
    for (const auto &p : pending.hostSignalFences) {
        if (p.first) [p.first gmMarkCompletedGeneration:p.second];
    }
}

- (NSError * _Nullable)gmSubmitBatches:(gm::native::mtl::PendingAsyncCompletion &)outPending {
    const SurfaceWriteOwner surfaceOwner((__bridge const void *)self);
    outPending = {};
    std::vector<gm::native::mtl::ExecBatch> work;
    // The submit queue is the sole writer until completion polling starts.
    // A later batch can fail after an earlier batch has already reached the GPU.
    auto &retainList = _inFlightRetainedObjects;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        work.swap(_batches);
        for (const auto &pd : _pendingDrawables) {
            if (pd.drawable) {
                retainList.push_back(pd.drawable);
            }
        }
    }

    GarnetNativeCommandQueue *queue = self.commandQueue;
    gm::native::NativeTimelineBackendOps tlOps{};
    const gm::native::NativeTimelineRoPage *tlRoPage = nullptr;
    bool hasKernelTimelineDag = false;
    if (_core) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner && _core->runner->is_initialized()) {
            tlOps = _core->runner->timeline_backend();
            tlRoPage = _core->runner->timeline_ro_page();
            hasKernelTimelineDag = (tlOps.create != nullptr && tlOps.submit_timeline != nullptr);
        }
    }

    std::vector<gm::native::NativeTimelineSubmitWait> pendingKernelWaits;
    struct HostWait {
        GarnetNativeEvent *first = nil;
        uint64_t second = 0ull;
        uint64_t timeoutMS = 0ull;
    };
    std::vector<HostWait> pendingHostWaits;
    struct PendingSampleMarker {
        GarnetNativeCounterSampleBuffer *csb = nil;
        NSUInteger sampleIndex = 0u;
        uint64_t dstGpuVA = 0ull;
        bool invL2 = false;
    };
    std::vector<PendingSampleMarker> pendingBeforeCompute;

    auto retainObj = [&](id obj) {
        if (obj) {
            retainList.push_back(obj);
        }
    };

    auto recordTicket = [&](gm::native::PendingGpuEngine engine,
                            uint64_t seq,
                            uint64_t compSeq,
                            gm::native::NativeSubmitResult &result) {
        // A synchronous wait can fail after submission has returned a ticket.
        if (seq || compSeq) {
            outPending.tickets.push_back({engine, seq, compSeq});
        } else if (result.ok && !result.completed) {
            _retirementUnconfirmed = YES;
            result.ok = false;
            result.error = "missing GPU retirement ticket";
        }
    };

    gm::native::NativeTimelineEvent *queueTl =
        (queue && hasKernelTimelineDag) ? [queue gmEnsureQueueTimeline:tlOps roPage:tlRoPage] : nullptr;

    auto waitCrossEngineCpu = [&](const gm::native::CrossEngineOrderPlan &plan,
                                  const char *label) -> NSError * {
        if (plan.wait_sdma_cpu && plan.sdma_cpu_seq != 0ull) {
            std::string serr;
            if (!_core->runner || !_core->runner->wait_sdma_seqno(plan.sdma_cpu_seq, outPending.timeoutNS, serr)) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"%s SDMA wait failed: %s", label, serr.c_str()]);
            }
        }
        if (plan.wait_compute_cpu && plan.compute_cpu_seq != 0ull) {
            std::string cerr;
            if (!_core->runner || !_core->runner->wait_seqno(plan.compute_cpu_seq, outPending.timeoutNS, cerr)) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"%s Compute wait failed: %s", label, cerr.c_str()]);
            }
        }
        if (plan.wait_gfx_cpu && (plan.gfx_cpu_seq != 0ull || plan.gfx_comp_cpu_seq != 0ull)) {
            gm::native::NativeGfxRunner *gfx = nullptr;
            {
                std::lock_guard<std::mutex> gLock(_core->gfxMutex);
                gfx = _core->gfxRunner.get();
            }
            if (!gfx) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"%s GFX runner unavailable", label]);
            }
            std::string gerr;
            if (plan.gfx_cpu_seq != 0ull && !gfx->wait_seqno(plan.gfx_cpu_seq, outPending.timeoutNS, gerr)) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"%s GFX wait failed: %s", label, gerr.c_str()]);
            }
            if (plan.gfx_comp_cpu_seq != 0ull && !gfx->wait_comp_seqno(plan.gfx_comp_cpu_seq, outPending.timeoutNS, gerr)) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"%s GFX gang wait failed: %s", label, gerr.c_str()]);
            }
        }
        if (queue && plan.has_cpu_wait()) {
            [queue gmClearWaitedEngines:plan];
        }
        return nil;
    };

    auto poisonAllRemaining = [&](size_t idx, NSError *err) {
        NSString *reason = err.localizedDescription ?: @"prior batch failed";
        for (GarnetNativeTexture *tex : outPending.iosurfaceWriteSyncTextures) [tex gmAbandonIoSurfaceWrite];
        for (GarnetNativeTexture *tex : outPending.repitchedWriteSyncTextures) [tex gmAbandonRepitchWrite];
        outPending.iosurfaceWriteSyncTextures.clear();
        outPending.repitchedWriteSyncTextures.clear();
        for (GarnetNativeEvent *ev : outPending.kernelSignaledEvents) {
            if (ev) [ev gmPoisonWithReason:reason];
        }
        for (const auto &p : outPending.hostSignalEvents) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        for (const auto &p : outPending.hostSignalFences) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        [self gmPoisonRemainingSignalsIn:work afterIndex:idx error:err];
    };

    auto flushPendingHostWaits = [&]() -> NSError * {
        for (const auto &pw : pendingHostWaits) {
            if (!pw.first) continue;
            NSError *waitErr = nil;
            const auto wr = [pw.first gmWaitForValue:pw.second
                                           timeoutMS:pw.timeoutMS ? pw.timeoutMS
                                                                  : gm::native::mtl::kDefaultSyncWaitTimeoutMS
                                               error:&waitErr];
            if (wr != gm::native::mtl::EventWaitResult::Satisfied) {
                return waitErr ?: gm::native::mtl::make_native_objc_error(4, @"event wait failed");
            }
        }
        pendingHostWaits.clear();
        return nil;
    };

    auto flushPendingTicketsNow = [&]() -> NSError * {
        if (outPending.tickets.empty()) {
            return nil;
        }
        NSError *werr = [self gmWaitTickets:outPending.tickets timeoutNS:outPending.timeoutNS];
        [self gmRunPostRetireCallbacks:(werr == nil && !_retirementUnconfirmed)];
        if (!werr) {
            [self gmFinalizeCompletionSignals:outPending error:nil];
        } else {
            for (GarnetNativeTexture *tex : outPending.iosurfaceWriteSyncTextures) [tex gmAbandonIoSurfaceWrite];
            for (GarnetNativeTexture *tex : outPending.repitchedWriteSyncTextures) [tex gmAbandonRepitchWrite];
        }
        outPending.tickets.clear();
        outPending.kernelSignaledEvents.clear();
        outPending.hostSignalEvents.clear();
        outPending.hostSignalFences.clear();
        outPending.iosurfaceWriteSyncTextures.clear();
        outPending.repitchedWriteSyncTextures.clear();
        return werr;
    };

    auto flushKernelWaitsForNonTimelineEngine = [&]() -> NSError * {
        for (const auto &kw : pendingKernelWaits) {
            if (!kw.event) continue;
            const auto ws = kw.event->wait(kw.value, outPending.timeoutNS, nullptr);
            if (ws != gm::native::TimelineWaitStatus::Satisfied) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"timeline wait before non-timeline op failed (%u)",
                                                  static_cast<unsigned>(ws)]);
            }
        }
        pendingKernelWaits.clear();
        return nil;
    };

    size_t retainListSyncedCount = 0u;
    auto syncManagedBuffersForBatch = [&](const gm::native::mtl::ExecBatch &b,
                                          bool consumeGl2Inv,
                                          bool &outNeedsGl2Inv) -> NSError * {
        using gm::native::mtl::sync_managed_dual_copy_buf;
        outNeedsGl2Inv = false;
        if (!_core || _core->managedDualCopyCount.load(std::memory_order_relaxed) == 0u) {
            return nil;
        }
        for (; retainListSyncedCount < retainList.size(); ++retainListSyncedCount) {
            id obj = retainList[retainListSyncedCount];
            if (obj && [obj isKindOfClass:[GarnetNativeBuffer class]]) {
                if (NSError *e = sync_managed_dual_copy_buf(
                        static_cast<GarnetNativeBuffer *>(obj), true, consumeGl2Inv, outNeedsGl2Inv)) return e;
            }
        }
        for (const auto &d : b.dispatches) {
            for (GarnetNativeBuffer *mbuf : d.retainedBuffers) {
                if (NSError *e = sync_managed_dual_copy_buf(mbuf, true, consumeGl2Inv, outNeedsGl2Inv)) return e;
            }
            for (size_t ti = 0u; ti < d.textures.size(); ++ti) {
                GarnetNativeTexture *tex = d.textures[ti];
                id parent = tex ? ([tex gmRootTexture] ?: tex).buffer : nil;
                if (parent && [parent isKindOfClass:[GarnetNativeBuffer class]]) {
                    const bool isW = (ti < d.textureWritten.size()) ? (d.textureWritten[ti] != 0u) : true;
                    if (NSError *e = sync_managed_dual_copy_buf(
                            static_cast<GarnetNativeBuffer *>(parent), isW, consumeGl2Inv, outNeedsGl2Inv)) return e;
                }
            }
        }
        for (const auto &c : b.copies) {
            if (NSError *e = sync_managed_dual_copy_buf(c.srcBuf, false, consumeGl2Inv, outNeedsGl2Inv)) return e;
            if (NSError *e = sync_managed_dual_copy_buf(c.dstBuf, true, consumeGl2Inv, outNeedsGl2Inv)) return e;
        }
        for (const auto &f : b.fills) {
            if (NSError *e = sync_managed_dual_copy_buf(f.dstBuf, true, consumeGl2Inv, outNeedsGl2Inv)) return e;
        }
        return nil;
    };

    if (NSError *failure = gm::native::mtl::plan_compute_batches(
            *_core, queue ? [queue gmEngineStateSnapshot] : gm::native::QueueEngineState{}, work)) {
        poisonAllRemaining(0u, failure);
        return failure;
    }

    /* Track same-CB IOSurface writers by (iosurface_id, plane) inline (0 heap allocs for <= 8).
     * Store bridged const void * in a trivial POD so SmallInlineVec's trivially-copyable
     * static_assert holds under libc++ and -fobjc-arc (writers are retained by retainObj). */
    struct IoSurfaceAliasEntry { uint64_t key; const void *tex; };
    gm::native::SmallInlineVec<IoSurfaceAliasEntry, 8u> cbWrittenIoSurfaceByKey;
    auto syncIoSurfaceAlias = [&](GarnetNativeTexture *tex, bool isWrite) {
        if (!tex) return;
        const uint64_t key = [tex gmIoSurfaceAliasKey];
        if (key == 0ull) return;
        GarnetNativeTexture *root = [tex gmRootTexture];
        size_t foundIdx = cbWrittenIoSurfaceByKey.size();
        for (size_t i = 0u; i < cbWrittenIoSurfaceByKey.size(); ++i) {
            if (cbWrittenIoSurfaceByKey[i].key == key) { foundIdx = i; break; }
        }
        GarnetNativeTexture *prevWriter =
            (foundIdx < cbWrittenIoSurfaceByKey.size() && cbWrittenIoSurfaceByKey[foundIdx].tex)
                ? (__bridge GarnetNativeTexture *)cbWrittenIoSurfaceByKey[foundIdx].tex
                : nil;
        if (prevWriter && [prevWriter gmRootTexture] != root) {
            if (NSError *werr = flushPendingTicketsNow()) {
                [self gmRecordEncodeError:werr];
            } else {
                /* flushPendingTicketsNow() already published all RenderPass and queued Compute/Blit
                 * writers; only publish directly if writer remained un-flushed in outPending. */
                auto &written = outPending.iosurfaceWriteSyncTextures;
                auto wit = std::find(written.begin(), written.end(), prevWriter);
                if (wit != written.end()) {
                    (void)[prevWriter gmSyncToIoSurfaceWithError:nil];
                    written.erase(wit);
                }
            }
            cbWrittenIoSurfaceByKey[foundIdx].tex = nullptr;
        }
        if (isWrite) {
            const void *rawTex = (__bridge const void *)tex;
            if (foundIdx < cbWrittenIoSurfaceByKey.size()) cbWrittenIoSurfaceByKey[foundIdx].tex = rawTex;
            else cbWrittenIoSurfaceByKey.push_back({key, rawTex});
        }
    };

    auto prepareIoSurface = [&](GarnetNativeTexture *tex, bool isWrite,
                                gm::native::NativeSubmitOptions &opts,
                                bool allowGpuFenceWait,
                                std::vector<GarnetNativeTexture *> *outBatchWrittenIoAccel) {
        retainObj(tex);
        syncIoSurfaceAlias(tex, isWrite);
        auto &written = outPending.iosurfaceWriteSyncTextures;
        const bool firstWrite = isWrite && std::find(written.begin(), written.end(), tex) == written.end();
        if ([tex gmIsIoAccelVram]) {
            uint64_t ftok = 0ull, fval = 0ull;
            const BOOL synced = [tex gmSyncIoAccelSeedWithSkipPageon:NO forWrite:(isWrite ? YES : NO)
                                                       outFenceToken:&ftok outFenceValue:&fval error:nil];
            gm::native::mtl::attach_external_iosurface_fence_wait(
                _core.get(), tlOps, tlRoPage, hasKernelTimelineDag, outPending.timeoutNS,
                ftok, fval, allowGpuFenceWait, outPending.importedWaitTimelines, opts.waits);
            if (!synced || [tex gmConsumeIoAccelNeedsGl2Inv]) opts.skip_start_barrier = false;
            if (firstWrite && outBatchWrittenIoAccel) outBatchWrittenIoAccel->push_back(tex);
        } else if ([tex gmIsIoSurfaceHostImport]) {
            [tex gmBeginIoSurfaceUse:isWrite overwrite:NO];
            if ([tex gmConsumeIoAccelNeedsGl2Inv]) opts.skip_start_barrier = false;
            if (isWrite) opts.force_sync_wait = true;
        } else {
            [tex gmBeginIoSurfaceUse:firstWrite overwrite:NO];
        }
        if (firstWrite) written.push_back(tex);
    };

    struct SubmitInFlightGuard {
        std::atomic<uint32_t> &cnt;
        explicit SubmitInFlightGuard(std::atomic<uint32_t> &c) : cnt(c) {
            cnt.fetch_add(1u, std::memory_order_acq_rel);
        }
        ~SubmitInFlightGuard() { cnt.fetch_sub(1u, std::memory_order_acq_rel); }
    } submitGuard(_core->submitInFlight);

    for (size_t batchIdx = 0; batchIdx < work.size(); ++batchIdx) {
        const auto &batch = work[batchIdx];
        bool batchManagedNeedsGl2Inv = false;
        if (batch.kind == gm::native::mtl::ExecBatchKind::Compute ||
            batch.kind == gm::native::mtl::ExecBatchKind::BlitCopy ||
            batch.kind == gm::native::mtl::ExecBatchKind::BlitFill ||
            batch.kind == gm::native::mtl::ExecBatchKind::RenderPass ||
            batch.kind == gm::native::mtl::ExecBatchKind::External ||
            batch.kind == gm::native::mtl::ExecBatchKind::AsyncWork) {
            const bool consumeGl2 = (batch.kind == gm::native::mtl::ExecBatchKind::Compute ||
                                     batch.kind == gm::native::mtl::ExecBatchKind::RenderPass);
            if (NSError *merr = syncManagedBuffersForBatch(batch, consumeGl2, batchManagedNeedsGl2Inv)) {
                poisonAllRemaining(batchIdx, merr);
                return merr;
            }
        }
        if (batch.kind == gm::native::mtl::ExecBatchKind::WaitEvent) {
            /* Signals deferred to ticket retirement must land before this CB blocks:
             * the awaited value may depend on them. */
            if (!outPending.hostSignalEvents.empty() || !outPending.hostSignalFences.empty()) {
                if (NSError *te = flushPendingTicketsNow()) {
                    poisonAllRemaining(batchIdx, te);
                    return te;
                }
            }
            if (batch.event) {
                retainObj(batch.event);
                /* A kernel-side dependency cannot carry a caller timeout; wait on the host then. */
                if (hasKernelTimelineDag && batch.waitTimeoutMS == 0ull &&
                    [batch.event gmBindKernelTimeline:tlOps roPage:tlRoPage error:nil]) {
                    gm::native::NativeTimelineEvent *ke = [batch.event gmKernelTimelineEvent];
                    /* A value nobody has submitted yet is waited for here, without the submit
                     * lock that the signaling command buffer may need. */
                    if (ke && ke->is_scheduled(batch.syncValue)) {
                        pendingKernelWaits.push_back({ke, batch.syncValue, 0u});
                        continue;
                    }
                }
                /* Listeners of events the GPU signalled run when the tickets retire, and one of them may
                 * be what signals the awaited value. */
                if (!outPending.kernelSignaledEvents.empty()) {
                    if (NSError *te = flushPendingTicketsNow()) {
                        poisonAllRemaining(batchIdx, te);
                        return te;
                    }
                }
                pendingHostWaits.push_back({batch.event, batch.syncValue, batch.waitTimeoutMS});
            }
            continue;
        }

        if (batch.kind == gm::native::mtl::ExecBatchKind::SignalEvent) {
            if (batch.event) {
                retainObj(batch.event);
                if (outPending.tickets.empty() && queue) {
                    /* It also follows what earlier command buffers of the queue left running. */
                    const auto busy = [queue gmEngineStateSnapshot];
                    using Engine = gm::native::PendingGpuEngine;
                    if (busy.last_compute_seq) outPending.tickets.push_back({Engine::Compute, busy.last_compute_seq, 0ull});
                    if (busy.last_sdma_seq) outPending.tickets.push_back({Engine::Sdma, busy.last_sdma_seq, 0ull});
                    if (busy.last_gfx_seq || busy.last_gfx_comp_seq)
                        outPending.tickets.push_back({Engine::Gfx, busy.last_gfx_seq, busy.last_gfx_comp_seq});
                }
                if (outPending.tickets.empty()) {
                    if (NSError *he = flushPendingHostWaits()) {
                        poisonAllRemaining(batchIdx, he);
                        return he;
                    }
                    if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                        poisonAllRemaining(batchIdx, ke);
                        return ke;
                    }
                    NSError *sigErr = nil;
                    if (![batch.event gmSignalValue:batch.syncValue error:&sigErr]) {
                        NSError *ret = sigErr ?: gm::native::mtl::make_native_objc_error(4, @"signal event failed");
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                } else {
                    /* A deferred signal must still follow every wait encoded before it. */
                    if (NSError *he = flushPendingHostWaits()) {
                        poisonAllRemaining(batchIdx, he);
                        return he;
                    }
                    if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                        poisonAllRemaining(batchIdx, ke);
                        return ke;
                    }
                    outPending.hostSignalEvents.push_back({batch.event, batch.syncValue});
                }
            }
            continue;
        }

        if (batch.kind == gm::native::mtl::ExecBatchKind::Compute) {
            if (NSError *ie = gm::native::mtl::resolve_indirect_thread_dispatches(work[batchIdx].dispatches)) {
                poisonAllRemaining(batchIdx, ie);
                return ie;
            }
            const bool samplesFollow = batchIdx + 1u < work.size() &&
                work[batchIdx + 1u].kind == gm::native::mtl::ExecBatchKind::SampleTimestamp;
            if (batch.dispatches.empty() && pendingBeforeCompute.empty() && !samplesFollow) continue;
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            std::vector<gm::native::NativeTimelineSubmitWait> computeKernelWaits;
            if (!pendingKernelWaits.empty()) {
                auto waitPlan = gm::native::plan_compute_kernel_waits(
                    pendingKernelWaits, hasKernelTimelineDag, gm::native::kTimelineMaxDeps);
                if (!waitPlan.ok) {
                    NSError *perr = gm::native::mtl::make_native_objc_error(
                        4, waitPlan.error.empty()
                               ? @"invalid compute timeline wait"
                               : [NSString stringWithUTF8String:waitPlan.error.c_str()]);
                    poisonAllRemaining(batchIdx, perr);
                    return perr;
                }
                if (waitPlan.needs_cpu_flush) {
                    for (const auto &kw : waitPlan.cpu_fallback_waits) {
                        if (!kw.event) continue;
                        const auto ws = kw.event->wait(kw.value, outPending.timeoutNS, nullptr);
                        if (ws != gm::native::TimelineWaitStatus::Satisfied) {
                            NSError *kerr = gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"compute timeline wait fallback failed (%u)",
                                                              static_cast<unsigned>(ws)]);
                            poisonAllRemaining(batchIdx, kerr);
                            return kerr;
                        }
                    }
                }
                computeKernelWaits = std::move(waitPlan.gpu_submit_waits);
                pendingKernelWaits.clear();
            }
            /* Cross-engine ordering before Compute: chain GFX via GPU timeline DAG
             * when available; current kext ABI rejects DMA in SUBMIT_TIMELINE so SDMA
             * waits safely on CPU until kext SDMA timeline support lands. */
            gm::native::CrossEngineOrderPlan computeOrder{};
            if (queue) {
                gm::native::CrossEngineCaps caps{};
                caps.has_kernel_timeline_dag = (hasKernelTimelineDag && queueTl != nullptr);
                caps.sdma_supports_timeline_dag = false;
                caps.target_supports_timeline = true;
                computeOrder = gm::native::plan_cross_engine_order(
                    gm::native::PendingGpuEngine::Compute,
                    [queue gmEngineStateSnapshot], caps);
                if (NSError *oe = waitCrossEngineCpu(computeOrder, "Compute")) {
                    poisonAllRemaining(batchIdx, oe);
                    return oe;
                }
                if (computeOrder.gpu_timeline_wait_val != 0ull && queueTl) {
                    if (computeKernelWaits.size() < gm::native::kTimelineMaxDeps) {
                        computeKernelWaits.push_back({queueTl, computeOrder.gpu_timeline_wait_val, 0u});
                    } else if (queueTl->wait(computeOrder.gpu_timeline_wait_val, outPending.timeoutNS, nullptr) !=
                               gm::native::TimelineWaitStatus::Satisfied) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, @"cross-engine Compute timeline wait fallback failed");
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                }
            }

            std::vector<gm::native::NativeCompiledKernel> kernels;
            std::vector<gm::native::NativeCompiledKernel> partialKernels;
            std::vector<uint8_t> hasPartial(batch.dispatches.size(), 0u);
            kernels.resize(batch.dispatches.size());
            partialKernels.resize(batch.dispatches.size());
            bool anyPartial = false;

            for (size_t i = 0; i < batch.dispatches.size(); ++i) {
                const auto &item = batch.dispatches[i];
                retainObj(item.pipeline);
                for (GarnetNativeBuffer *rb : item.retainedBuffers) {
                    retainObj(rb);
                }
                for (GarnetNativeTexture *tex : item.textures) {
                    retainObj(tex);
                }
                if (item.hasPrebuiltKernel) {
                    kernels[i] = item.prebuiltKernel;
                    for (GarnetNativeTexture *tex : item.writtenTextures) [tex gmInvalidateHiZ];
                    continue;
                }
                NSError *compErr = nil;
                if (![item.pipeline gmGetKernelForLocalSize:item.local
                                                    partial:NO
                                                  outKernel:kernels[i]
                                                      error:&compErr]) {
                    NSError *ret = compErr ?: gm::native::mtl::make_native_objc_error(3, @"pipeline compile failed");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                if (item.useDispatchThreads && item.isNonUniform &&
                    gm_native_partial_tg_env_enabled(nullptr)) {
                    if (![item.pipeline gmGetKernelForLocalSize:item.local
                                                        partial:YES
                                                      outKernel:partialKernels[i]
                                                          error:&compErr]) {
                        NSError *ret = compErr ?: gm::native::mtl::make_native_objc_error(
                            3, @"partial threadgroup variant compile failed");
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    hasPartial[i] = 1u;
                    anyPartial = true;
                }
            }

            std::vector<gm::native::NativeDispatchSpec> specs;
            specs.reserve(batch.dispatches.size());
            bool heapImages = false;
            bool untrackedImages = false;
            for (size_t i = 0; i < batch.dispatches.size(); ++i) {
                const auto &item = batch.dispatches[i];
                gm::native::NativeDispatchSpec spec;
                spec.kernel = &kernels[i];
                spec.partial_kernel = hasPartial[i] ? &partialKernels[i] : nullptr;
                spec.threads[0] = item.local[0];
                spec.threads[1] = item.local[1];
                spec.threads[2] = item.local[2];
                spec.groups[0] = item.groups[0];
                spec.groups[1] = item.groups[1];
                spec.groups[2] = item.groups[2];
                spec.use_dispatch_threads = item.useDispatchThreads;
                spec.dispatch_threads[0] = item.grid[0];
                spec.dispatch_threads[1] = item.grid[1];
                spec.dispatch_threads[2] = item.grid[2];
                spec.custom_stage_table_va = item.imageTableVA;
                spec.use_raw_user_data = item.rawUserSgprs != 0u;
                spec.raw_num_user_sgprs = item.rawUserSgprs;
                std::copy(std::begin(item.rawUserData), std::end(item.rawUserData), spec.raw_user_data);
                spec.address_check = item.addressCheck;
                spec.barrier_before = item.barrierBefore;
                spec.is_indirect = item.indirectVA != 0ull;
                spec.indirect_args_va = item.indirectVA;
                spec.indirect_args_bo_id = item.indirectBoId;
                spec.indirect_args_offset = item.indirectOffset;
                if (kernels[i].bindings && kernels[i].bindings->uses_heap) {
                    spec.tier2_heap_va = _core->resourceHeap.user_value(_core->runner->zero_page_va());
                    heapImages = true;
                }
                spec.dynamic_lds_bytes = item.dynamicLdsBytes;
                spec.buffer_vas = item.bufferVAs;
                spec.buffer_access_flags = item.bufferAccessFlags;
                spec.buffer_ranges = item.bufferRanges;
                if (!item.textures.empty()) {
                    std::vector<std::pair<uint64_t, bool>> texBoWrites;
                    texBoWrites.reserve(item.textures.size());
                    for (size_t ti = 0; ti < item.textures.size(); ++ti) {
                        GarnetNativeTexture *tex = item.textures[ti];
                        if (!tex) continue;
                        GarnetNativeTexture *rootTex = [tex gmRootTexture] ?: tex;
                        uint64_t tva = [rootTex gmBaseGpuVA];
                        if (rootTex.buffer && [rootTex.buffer respondsToSelector:@selector(gmBaseGpuVA)]) {
                            const uint64_t bva = [rootTex.buffer gmBaseGpuVA];
                            if (bva != 0ull) tva = bva;
                        }
                        const bool isWrite =
                            (ti < item.textureWritten.size())
                                ? (item.textureWritten[ti] != 0u)
                                : (std::find(item.writtenTextures.begin(), item.writtenTextures.end(), tex) !=
                                   item.writtenTextures.end());
                        texBoWrites.push_back({tva, isWrite});
                    }
                    if (!gm::native::gm_native_append_texture_hazards(
                            spec.buffer_ranges, spec.buffer_vas, spec.buffer_access_flags, texBoWrites)) {
                        untrackedImages = true;
                    }
                } else if (item.imageTableVA != 0ull) {
                    /* Custom stage table without tracked texture list: fail closed. */
                    untrackedImages = true;
                }
                specs.push_back(std::move(spec));
            }

            gm::native::NativeSubmitOptions opts;
            opts.partial_tg_override = anyPartial ? 1 : -1;
            if (batchManagedNeedsGl2Inv) opts.skip_start_barrier = false;
            /* Fail closed to conservative per-dispatch barriers only when tier-2 heap
             * or untracked/overflowing image bindings are present. */
            if (heapImages || untrackedImages)
                opts.hazard_track_override = 0;

            opts.waits.swap(computeKernelWaits);
            std::vector<GarnetNativeTexture *> batchWrittenIoAccel;

            /* Prepare IOSurface textures bound to compute dispatches (outside runnerMutex). */
            for (const auto &item : batch.dispatches) {
                for (size_t ti = 0; ti < item.textures.size(); ++ti) {
                    GarnetNativeTexture *tex = item.textures[ti];
                    const bool isWrite =
                        (ti < item.textureWritten.size())
                            ? (item.textureWritten[ti] != 0u)
                            : (std::find(item.writtenTextures.begin(), item.writtenTextures.end(), tex) !=
                               item.writtenTextures.end());
                    if (tex && [tex gmIsRepitchedShadow]) {
                        if (isWrite) {
                            auto &rWritten = outPending.repitchedWriteSyncTextures;
                            if (std::find(rWritten.begin(), rWritten.end(), tex) == rWritten.end()) {
                                [tex gmBeginRepitchWrite:NO];
                                rWritten.push_back(tex);
                            }
                        } else {
                            [tex gmSyncFromParentBuffer];
                        }
                    }
                    if (!tex || ![tex gmHasIoSurface]) continue;
                    prepareIoSurface(tex, isWrite, opts, true, &batchWrittenIoAccel);
                }
            }

            /* Fuse immediately preceding and trailing SampleTimestamp batches into this
             * compute IB so start/end timestamps bracket dispatches with zero extra submit. */
            struct FusedSample {
                GarnetNativeCounterSampleBuffer *csb = nil;
                NSUInteger sampleIndex = 0u;
                uint32_t dispatchIndex = 0u;
                uint64_t dstGpuVA = 0ull;
                bool invL2 = false;
            };
            std::vector<FusedSample> fusedSamples;
            for (const auto &m : pendingBeforeCompute) {
                fusedSamples.push_back({m.csb, m.sampleIndex, 0u, m.dstGpuVA, m.invL2});
            }
            pendingBeforeCompute.clear();
            while (batchIdx + 1u < work.size() &&
                   work[batchIdx + 1u].kind == gm::native::mtl::ExecBatchKind::SampleTimestamp) {
                const auto &tsB = work[batchIdx + 1u];
                if (tsB.tsDstGpuVA != 0ull) {
                    fusedSamples.push_back({tsB.counterBuffer, tsB.sampleIndex,
                                            static_cast<uint32_t>(specs.size()),
                                            tsB.tsDstGpuVA, tsB.tsInvL2});
                }
                ++batchIdx;
            }
            for (const auto &fs : fusedSamples) {
                retainObj(fs.csb);
                /* Reset sentinel outside runnerMutex to avoid deadlock when waiting on prior slot. */
                NSError *prepErr = nil;
                if (fs.csb && ![fs.csb gmPrepareSlotForSample:fs.sampleIndex
                                          timeoutNS:outPending.timeoutNS
                                              error:&prepErr]) {
                    NSError *ret = prepErr ?: gm::native::mtl::make_native_objc_error(
                        4, @"failed to prepare timestamp slot");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                opts.timestamp_writes.push_back({fs.dispatchIndex, fs.dstGpuVA, fs.invL2});
            }

            /* Fuse immediately following kernel-timeline SignalEvents onto RDNA4_SEL_SUBMIT_TIMELINE. */
            if (hasKernelTimelineDag) {
                while (batchIdx + 1u < work.size() &&
                       work[batchIdx + 1u].kind == gm::native::mtl::ExecBatchKind::SignalEvent &&
                       opts.signals.size() < gm::native::kTimelineMaxDeps) {
                    const auto &sigB = work[batchIdx + 1u];
                    if (sigB.event &&
                        [sigB.event gmBindKernelTimeline:tlOps roPage:tlRoPage error:nil]) {
                        gm::native::NativeTimelineEvent *ke = [sigB.event gmKernelTimelineEvent];
                        if (ke) {
                            retainObj(sigB.event);
                            opts.signals.push_back({ke, sigB.syncValue, 0u});
                            outPending.kernelSignaledEvents.push_back(sigB.event);
                            ++batchIdx;
                            continue;
                        }
                    }
                    break;
                }
            }

            uint64_t computeTlSig = 0ull;
            if (queue && queueTl && computeOrder.emit_gpu_timeline_signal &&
                opts.signals.size() < gm::native::kTimelineMaxDeps) {
                /* Keep pure-Compute queues on Same-VMID UMQ; only emit queueTl signal when
                 * GFX is active on this queue or follows later in this command buffer. */
                const auto qSnap = [queue gmEngineStateSnapshot];
                bool needQueueTlSig = !batchWrittenIoAccel.empty() ||
                    (qSnap.last_gfx_seq != 0ull || qSnap.last_gfx_tl_val != 0ull);
                for (size_t k = batchIdx + 1u; !needQueueTlSig && k < work.size(); ++k) {
                    if (work[k].kind == gm::native::mtl::ExecBatchKind::RenderPass) {
                        needQueueTlSig = true;
                    }
                }
                if (needQueueTlSig) {
                    computeTlSig = [queue gmAllocQueueTimelineVal];
                    opts.signals.push_back({queueTl, computeTlSig, 0u});
                }
            }

            static const bool kEnvSyncSubmit = []() {
                const char *v = std::getenv("GARNET_NATIVE_SYNC_SUBMIT");
                return v && v[0] == '1';
            }();
            const bool needSyncWait = opts.force_sync_wait || kEnvSyncSubmit;
            if (needSyncWait) {
                /* Submit asynchronously under runnerMutex, then block on wait_seqno
                 * outside runnerMutex so concurrent queues are not serialized. */
                opts.force_async_submit = true;
            }
            gm::native::NativeSubmitResult res;
            uint64_t seq = 0ull;
            {
                std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                res = _core->runner->run_dispatches_async(specs, opts, seq);
            }
            if (res.ok && needSyncWait && seq != 0ull) {
                std::string werr;
                if (!_core->runner->wait_seqno(seq, opts.timeout_ns, werr)) {
                    res.ok = false;
                    res.error = werr.empty() ? "wait_seqno failed" : werr;
                }
            }
            recordTicket(gm::native::PendingGpuEngine::Compute, seq, 0ull, res);
            if (!res.ok) {
                NSError *ret = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"UMQ dispatch failed: %s", res.error.c_str()]);
                poisonAllRemaining(batchIdx, ret);
                return ret;
            }
            for (const auto &fs : fusedSamples) {
                [fs.csb gmMarkSlotSampled:fs.sampleIndex retireSeq:seq];
            }
            gm::native::mtl::publish_compute_ioaccel_writes(
                batchWrittenIoAccel, queueTl, computeTlSig, outPending.iosurfaceWriteSyncTextures);
            if (queue) {
                [queue gmSetLastComputeSeq:seq tlVal:computeTlSig];
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::BlitCopy) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            auto prepareSdmaCopyOrder = [&]() -> NSError * {
                if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                    return ke;
                }
                if (queue) {
                    gm::native::CrossEngineCaps caps{};
                    caps.has_kernel_timeline_dag = (hasKernelTimelineDag && queueTl != nullptr);
                    caps.sdma_supports_timeline_dag = false;
                    caps.target_supports_timeline = false;
                    const auto sdmaOrder = gm::native::plan_cross_engine_order(
                        gm::native::PendingGpuEngine::Sdma,
                        [queue gmEngineStateSnapshot], caps);
                    if (NSError *oe = waitCrossEngineCpu(sdmaOrder, "BlitCopy")) {
                        return oe;
                    }
                }
                return nil;
            };

            if (NSError *se = prepareSdmaCopyOrder()) {
                poisonAllRemaining(batchIdx, se);
                return se;
            }
            auto submitSdmaCopiesOrCompute = [&](const std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> &ops) -> NSError * {
                uint64_t seq = 0ull;
                gm::native::NativeSubmitResult res;
                {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    res = _core->runner->run_sdma_copies_async(ops, outPending.timeoutNS, seq);
                }
                if (res.ok) {
                    const auto eng = res.is_sdma ? gm::native::PendingGpuEngine::Sdma
                                                 : gm::native::PendingGpuEngine::Compute;
                    recordTicket(eng, seq, 0ull, res);
                    if (queue) {
                        if (res.is_sdma) [queue gmSetLastSdmaSeq:seq];
                        else [queue gmSetLastComputeSeq:seq tlVal:0ull];
                    }
                    return nil;
                }
                if (res.error.find("-12") != std::string::npos) {
                    std::string kerr;
                    std::vector<gm::native::NativeDispatchSpec> specs;
                    specs.reserve(ops.size());
                    gm::native::NativeSubmitOptions copts{};
                    copts.timeout_ns = outPending.timeoutNS;
                    uint64_t cseq = 0ull;
                    gm::native::NativeSubmitResult cres;
                    {
                        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                        const auto *k = gm::native::mtl::ensure_meta_buffer_blit_kernel_locked(*_core, false, kerr);
                        if (k) {
                            for (const auto &op : ops) {
                                gm::native::NativeDispatchSpec sp{};
                                sp.kernel = k;
                                sp.threads[0] = 64u;
                                sp.groups[0] = gm_native_compute_blit_groups_x(op.byte_count);
                                sp.use_raw_user_data = true;
                                sp.raw_num_user_sgprs = 6u;
                                gm_native_compute_blit_pack_copy_sgprs(op.src_va, op.dst_va, op.byte_count, sp.raw_user_data);
                                specs.push_back(sp);
                            }
                            cres = _core->runner->run_dispatches_async(specs, copts, cseq);
                        }
                    }
                    if (cres.ok) {
                        recordTicket(gm::native::PendingGpuEngine::Compute, cseq, 0ull, cres);
                        if (queue) [queue gmSetLastComputeSeq:cseq tlVal:0ull];
                        return nil;
                    }
                }
                recordTicket(gm::native::PendingGpuEngine::Sdma, seq, 0ull, res);
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"SDMA copy failed: %s", res.error.c_str()]);
            };

            std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> sdmaOps;
            for (const auto &c : batch.copies) {
                retainObj(c.srcBuf);
                retainObj(c.dstBuf);
                uint64_t rem = c.size;
                uint64_t sVA = c.srcVA;
                uint64_t dVA = c.dstVA;
                while (rem > 0ull) {
                    const uint64_t chunk = std::min<uint64_t>(rem, GM_NATIVE_SDMA7_COPY_LINEAR_MAX_BYTES);
                    sdmaOps.push_back({sVA, dVA, chunk});
                    sVA += chunk;
                    dVA += chunk;
                    rem -= chunk;
                    if (sdmaOps.size() >= gm::native::mtl::kMaxSdmaCopiesPerBatch) {
                        if (NSError *ret = submitSdmaCopiesOrCompute(sdmaOps)) {
                            poisonAllRemaining(batchIdx, ret);
                            return ret;
                        }
                        sdmaOps.clear();
                    }
                }
            }
            if (!sdmaOps.empty()) {
                if (NSError *ret = submitSdmaCopiesOrCompute(sdmaOps)) {
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::BlitFill) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            auto prepareSdmaFillOrder = [&]() -> NSError * {
                if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                    return ke;
                }
                if (queue) {
                    gm::native::CrossEngineCaps caps{};
                    caps.has_kernel_timeline_dag = (hasKernelTimelineDag && queueTl != nullptr);
                    caps.sdma_supports_timeline_dag = false;
                    caps.target_supports_timeline = false;
                    const auto fillOrder = gm::native::plan_cross_engine_order(
                        gm::native::PendingGpuEngine::Sdma,
                        [queue gmEngineStateSnapshot], caps);
                    if (NSError *oe = waitCrossEngineCpu(fillOrder, "BlitFill")) {
                        return oe;
                    }
                }
                return nil;
            };

            if (NSError *se = prepareSdmaFillOrder()) {
                poisonAllRemaining(batchIdx, se);
                return se;
            }
            /* Hoist fillOps across the SDMA sub-run so multiple aligned fills submit
             * in a single batched SDMA IB while flushing before unaligned edge copies. */
            std::vector<gm::native::NativeComputeRunner::NativeSdmaFillSpec> fillOps;
            auto flushFillOps = [&]() -> NSError * {
                if (fillOps.empty()) return nil;
                uint64_t seq = 0ull;
                gm::native::NativeSubmitResult res;
                {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    res = _core->runner->run_sdma_const_fills_async(
                        fillOps, outPending.timeoutNS, seq);
                }
                if (res.ok) {
                    fillOps.clear();
                    const auto eng = res.is_sdma ? gm::native::PendingGpuEngine::Sdma
                                                 : gm::native::PendingGpuEngine::Compute;
                    recordTicket(eng, seq, 0ull, res);
                    if (queue) {
                        if (res.is_sdma) [queue gmSetLastSdmaSeq:seq];
                        else [queue gmSetLastComputeSeq:seq tlVal:0ull];
                    }
                    return nil;
                }
                if (res.error.find("-12") != std::string::npos) {
                    std::string kerr;
                    std::vector<gm::native::NativeDispatchSpec> specs;
                    specs.reserve(fillOps.size());
                    gm::native::NativeSubmitOptions copts{};
                    copts.timeout_ns = outPending.timeoutNS;
                    uint64_t cseq = 0ull;
                    gm::native::NativeSubmitResult cres;
                    {
                        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                        const auto *k = gm::native::mtl::ensure_meta_buffer_blit_kernel_locked(*_core, true, kerr);
                        if (k) {
                            for (const auto &op : fillOps) {
                                gm::native::NativeDispatchSpec sp{};
                                sp.kernel = k;
                                sp.threads[0] = 64u;
                                sp.groups[0] = gm_native_compute_blit_groups_x(op.byte_count);
                                sp.use_raw_user_data = true;
                                sp.raw_num_user_sgprs = 5u;
                                gm_native_compute_blit_pack_fill_sgprs(
                                    op.dst_va, op.byte_count, static_cast<uint8_t>(op.u32_value & 0xFFu), sp.raw_user_data);
                                specs.push_back(sp);
                            }
                            cres = _core->runner->run_dispatches_async(specs, copts, cseq);
                        }
                    }
                    if (cres.ok) {
                        fillOps.clear();
                        recordTicket(gm::native::PendingGpuEngine::Compute, cseq, 0ull, cres);
                        if (queue) [queue gmSetLastComputeSeq:cseq tlVal:0ull];
                        return nil;
                    }
                }
                fillOps.clear();
                recordTicket(gm::native::PendingGpuEngine::Sdma, seq, 0ull, res);
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"SDMA const fill failed: %s",
                                                  res.error.c_str()]);
            };

            for (const auto &f : batch.fills) {
                retainObj(f.dstBuf);
                gm_native_sdma7_const_fill_plan_t fp = {};
                if (!gm_native_sdma7_plan_buffer_fill(f.dstVA, f.size, f.value, &fp)) {
                    NSError *ret = gm::native::mtl::make_native_objc_error(
                        5, @"fillBuffer invalid destination range");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                if (fp.has_head) {
                    if (NSError *fe = flushFillOps()) {
                        poisonAllRemaining(batchIdx, fe);
                        return fe;
                    }
                }
                if (fp.has_aligned_fill) {
                    uint64_t curVA = fp.aligned_va;
                    uint64_t rem = fp.aligned_bytes;
                    while (rem > 0ull) {
                        const uint64_t chunk = gm_native_sdma7_next_const_fill_chunk(rem);
                        if (chunk == 0ull) break;
                        fillOps.push_back({curVA, chunk, fp.u32_pattern});
                        curVA += chunk;
                        rem -= chunk;
                        if (fillOps.size() >= gm::native::mtl::kMaxSdmaCopiesPerBatch) {
                            if (NSError *fe = flushFillOps()) {
                                poisonAllRemaining(batchIdx, fe);
                                return fe;
                            }
                        }
                    }
                }
                if (fp.has_head || fp.has_tail) {
                    if (NSError *fe = flushFillOps()) {
                        poisonAllRemaining(batchIdx, fe);
                        return fe;
                    }
                    gm::native::NativeBuffer patBO = {};
                    std::string err;
                    {
                        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                        if (!_core->runner->alloc_buffer(256ull, false, patBO, err)) {
                            NSError *ret = gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"fillBuffer edge pattern alloc failed: %s",
                                                              err.c_str()]);
                            poisonAllRemaining(batchIdx, ret);
                            return ret;
                        }
                    }
                    if (!patBO.cpu) {
                        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                        _core->runner->free_buffer(patBO);
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, @"fillBuffer edge pattern buffer not CPU-mapped");
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    std::memset(patBO.cpu, f.value, 256u);
                    __atomic_thread_fence(__ATOMIC_RELEASE);
                    {
                        std::lock_guard<std::mutex> lock(_stateMutex);
                        _transientBuffers.push_back(patBO);
                    }
                    std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> edgeOps;
                    if (fp.has_head) {
                        edgeOps.push_back({patBO.gpu_va, fp.head_va, fp.head_bytes});
                    }
                    if (fp.has_tail) {
                        edgeOps.push_back({patBO.gpu_va, fp.tail_va, fp.tail_bytes});
                    }
                    uint64_t seq = 0ull;
                    gm::native::NativeSubmitResult res;
                    {
                        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                        res = _core->runner->run_sdma_copies_async(edgeOps, outPending.timeoutNS, seq);
                    }
                    const auto edgeEng = res.is_sdma ? gm::native::PendingGpuEngine::Sdma
                                                     : gm::native::PendingGpuEngine::Compute;
                    recordTicket(edgeEng, seq, 0ull, res);
                    if (!res.ok) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"SDMA fill edge copy failed: %s",
                                                          res.error.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    if (queue) {
                        if (res.is_sdma) [queue gmSetLastSdmaSeq:seq];
                        else [queue gmSetLastComputeSeq:seq tlVal:0ull];
                    }
                }
            }
            if (NSError *fe = flushFillOps()) {
                poisonAllRemaining(batchIdx, fe);
                return fe;
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::RenderPass) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            const bool isWs = gm::native::mtl::is_current_process_window_server();
            const bool asyncRender = gm::native::native_async_render_ready(
                isWs, std::getenv("GARNET_NATIVE_ASYNC_RENDER"));

            gm::native::mtl::RenderPassSubmitCtx rctx{};
            rctx.allow_async_render = asyncRender;
            rctx.managed_needs_gl2_inv = batchManagedNeedsGl2Inv;

            gm::native::CrossEngineOrderPlan gfxOrder{};
            uint64_t gfxTlSig = 0ull;
            if (queue) {
                gm::native::CrossEngineCaps caps{};
                caps.has_kernel_timeline_dag = (asyncRender && hasKernelTimelineDag && queueTl != nullptr);
                caps.sdma_supports_timeline_dag = false;
                /* Mesa chains ACE->link_dep->GFX serially whenever gang timeline deps are
                 * non-empty, which can deadlock the bounded 1024-entry task ring. Keep
                 * Task+Mesh gang passes on CPU-drained cross-engine waits + concurrent
                 * empty-dep gang submit until concurrent kernel gang timelines exist. */
                caps.target_supports_timeline = asyncRender && !batch.renderHasTaskDraws;
                gfxOrder = gm::native::plan_cross_engine_order(
                    gm::native::PendingGpuEngine::Gfx,
                    [queue gmEngineStateSnapshot], caps);
                if (NSError *oe = waitCrossEngineCpu(gfxOrder, "RenderPass")) {
                    poisonAllRemaining(batchIdx, oe);
                    return oe;
                }
                if (!asyncRender) {
                    /* Preserve strict sync boundary when GARNET_NATIVE_ASYNC_RENDER is off. */
                    if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                        poisonAllRemaining(batchIdx, ke);
                        return ke;
                    }
                    if (NSError *te = flushPendingTicketsNow()) {
                        poisonAllRemaining(batchIdx, te);
                        return te;
                    }
                } else {
                    if (caps.target_supports_timeline && !pendingKernelWaits.empty()) {
                        auto waitPlan = gm::native::plan_compute_kernel_waits(
                            pendingKernelWaits, caps.has_kernel_timeline_dag, gm::native::kTimelineMaxDeps);
                        if (!waitPlan.ok) {
                            NSError *perr = gm::native::mtl::make_native_objc_error(
                                4, waitPlan.error.empty()
                                       ? @"invalid render timeline wait"
                                       : [NSString stringWithUTF8String:waitPlan.error.c_str()]);
                            poisonAllRemaining(batchIdx, perr);
                            return perr;
                        }
                        if (waitPlan.needs_cpu_flush) {
                            for (const auto &kw : waitPlan.cpu_fallback_waits) {
                                if (!kw.event) continue;
                                if (kw.event->wait(kw.value, outPending.timeoutNS, nullptr) !=
                                    gm::native::TimelineWaitStatus::Satisfied) {
                                    NSError *kerr = gm::native::mtl::make_native_objc_error(
                                        4, @"render timeline wait fallback failed");
                                    poisonAllRemaining(batchIdx, kerr);
                                    return kerr;
                                }
                            }
                        }
                        rctx.timeline_waits = std::move(waitPlan.gpu_submit_waits);
                        pendingKernelWaits.clear();
                    } else if (!pendingKernelWaits.empty()) {
                        if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                            poisonAllRemaining(batchIdx, ke);
                            return ke;
                        }
                    }
                    if (gfxOrder.gpu_timeline_wait_val != 0ull && queueTl) {
                        if (rctx.timeline_waits.size() < gm::native::kTimelineMaxDeps) {
                            rctx.timeline_waits.push_back({queueTl, gfxOrder.gpu_timeline_wait_val, 0u});
                        } else if (queueTl->wait(gfxOrder.gpu_timeline_wait_val, outPending.timeoutNS, nullptr) !=
                                   gm::native::TimelineWaitStatus::Satisfied) {
                            NSError *ret = gm::native::mtl::make_native_objc_error(
                                4, @"cross-engine GFX timeline wait fallback failed");
                            poisonAllRemaining(batchIdx, ret);
                            return ret;
                        }
                    }
                    if (queueTl && gfxOrder.emit_gpu_timeline_signal &&
                        rctx.timeline_signals.size() < gm::native::kTimelineMaxDeps) {
                        /* Keep pure-GFX queues on Same-VMID UMQ; only emit queueTl signal when
                         * Compute is active on this queue or follows later in this command buffer. */
                        const auto qSnap = [queue gmEngineStateSnapshot];
                        bool needQueueTlSig = batch.renderWritesIoAccelVram ||
                            (qSnap.last_compute_seq != 0ull || qSnap.last_compute_tl_val != 0ull);
                        for (size_t k = batchIdx + 1u; !needQueueTlSig && k < work.size(); ++k) {
                            if (work[k].kind == gm::native::mtl::ExecBatchKind::Compute ||
                                work[k].kind == gm::native::mtl::ExecBatchKind::BlitCopy ||
                                work[k].kind == gm::native::mtl::ExecBatchKind::BlitFill) {
                                needQueueTlSig = true;
                            }
                        }
                        if (needQueueTlSig) {
                            gfxTlSig = [queue gmAllocQueueTimelineVal];
                            rctx.timeline_signals.push_back({queueTl, gfxTlSig, 0u});
                        }
                    }
                }
            } else {
                if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                    poisonAllRemaining(batchIdx, ke);
                    return ke;
                }
                if (NSError *te = flushPendingTicketsNow()) {
                    poisonAllRemaining(batchIdx, te);
                    return te;
                }
            }

            if (batch.renderBlock) {
                rctx.on_iosurface_use = syncIoSurfaceAlias;
                const bool allowRenderGpuWait = asyncRender && !batch.renderHasTaskDraws;
                rctx.on_iosurface_fence = [&](uint64_t tok, uint64_t val,
                                              std::vector<gm::native::NativeTimelineSubmitWait> &waits) {
                    gm::native::mtl::attach_external_iosurface_fence_wait(
                        _core.get(), tlOps, tlRoPage, hasKernelTimelineDag, outPending.timeoutNS,
                        tok, val, allowRenderGpuWait, outPending.importedWaitTimelines, waits);
                };
                if (gfxTlSig != 0ull && queueTl != nullptr) {
                    rctx.publish_syncobj_handle = queueTl->kernel_handle();
                    rctx.publish_fence_value = gfxTlSig;
                }
                gm::native::mtl::RenderPassSubmitOut rout{};
                NSError *rerr = batch.renderBlock(rctx, rout);
                if (rout.has_unpublished_iosurface_write) outPending.hasUnpublishedIoSurfaceWrite = true;
                if (!rout.retained_objects.empty()) {
                    retainList.insert(retainList.end(),
                                      rout.retained_objects.begin(),
                                      rout.retained_objects.end());
                }
                if (rout.retirement_unconfirmed) {
                    std::lock_guard<std::mutex> lock(_stateMutex);
                    _retirementUnconfirmed = YES;
                }
                if (rout.post_retire_block) {
                    std::lock_guard<std::mutex> lock(_stateMutex);
                    _postRetireCallbacks.push_back([rout.post_retire_block copy]);
                }
                if (rout.ticket.seqno != 0ull || rout.ticket.comp_seqno != 0ull) {
                    outPending.tickets.push_back(rout.ticket);
                    if (queue) {
                        [queue gmSetLastGfxSeq:rout.ticket.seqno
                                       compSeq:rout.ticket.comp_seqno
                                         tlVal:(rout.signal_committed ? gfxTlSig : 0ull)];
                    }
                }
                if (rerr) {
                    poisonAllRemaining(batchIdx, rerr);
                    return rerr;
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::AsyncWork) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            if (queue) {
                gm::native::CrossEngineCaps caps{};
                caps.has_kernel_timeline_dag = (hasKernelTimelineDag && queueTl != nullptr);
                caps.sdma_supports_timeline_dag = false;
                caps.target_supports_timeline = false;
                const auto workOrder = gm::native::plan_cross_engine_order(
                    batch.onComputeRing ? gm::native::PendingGpuEngine::Compute
                                        : gm::native::PendingGpuEngine::Sdma,
                    [queue gmEngineStateSnapshot], caps);
                if (NSError *oe = waitCrossEngineCpu(workOrder, "AsyncWork")) {
                    poisonAllRemaining(batchIdx, oe);
                    return oe;
                }
            }
            if (batch.asyncWorkBlock) {
                gm::native::NativeSubmitOptions surfaceOpts;
                for (const auto &surface : batch.surfaces) {
                    if ([surface.first gmHasIoSurface])
                        prepareIoSurface(surface.first, surface.second, surfaceOpts, false, nullptr);
                }
                gm::native::mtl::RenderPassSubmitOut wout{};
                NSError *werr = batch.asyncWorkBlock(wout);
                if (!wout.retained_objects.empty()) {
                    retainList.insert(retainList.end(),
                                      wout.retained_objects.begin(),
                                      wout.retained_objects.end());
                }
                if (wout.post_retire_block) {
                    std::lock_guard<std::mutex> lock(_stateMutex);
                    _postRetireCallbacks.push_back([wout.post_retire_block copy]);
                }
                if (wout.ticket.seqno != 0ull || wout.ticket.comp_seqno != 0ull) {
                    outPending.tickets.push_back(wout.ticket);
                    if (queue && wout.ticket.engine == gm::native::PendingGpuEngine::Sdma) {
                        [queue gmSetLastSdmaSeq:wout.ticket.seqno];
                    } else if (queue && wout.ticket.engine == gm::native::PendingGpuEngine::Compute) {
                        [queue gmSetLastComputeSeq:wout.ticket.seqno];
                    } else if (queue && wout.ticket.engine == gm::native::PendingGpuEngine::Gfx) {
                        [queue gmSetLastGfxSeq:wout.ticket.seqno compSeq:wout.ticket.comp_seqno tlVal:0ull];
                    }
                }
                /* A written host import must not be unlocked before the GPU is done. */
                if (!werr && surfaceOpts.force_sync_wait) werr = flushPendingTicketsNow();
                if (werr) {
                    poisonAllRemaining(batchIdx, werr);
                    return werr;
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::External) {
            // The block runs on the CPU: everything submitted before it has to finish.
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            if (NSError *te = flushPendingTicketsNow()) {
                poisonAllRemaining(batchIdx, te);
                return te;
            }
            if (batch.externalBlock) {
                NSError *extErr = batch.externalBlock();
                if (extErr) {
                    poisonAllRemaining(batchIdx, extErr);
                    return extErr;
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::SignalFence) {
            if (batch.fence) {
                retainObj(batch.fence);
                [batch.fence gmNoteSubmittedGeneration:batch.syncValue onQueue:queue];
                if (outPending.tickets.empty()) {
                    [batch.fence gmMarkCompletedGeneration:batch.syncValue];
                } else {
                    outPending.hostSignalFences.push_back({batch.fence, batch.syncValue});
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::WaitFence) {
            /* Work submitted to the same queue is ordered on the GPU already. */
            if (batch.fence && queue && [batch.fence gmSubmittedGeneration:batch.syncValue onQueue:queue]) {
                retainObj(batch.fence);
            } else if (batch.fence) {
                retainObj(batch.fence);
                if (NSError *te = flushPendingTicketsNow()) {
                    poisonAllRemaining(batchIdx, te);
                    return te;
                }
                NSError *waitErr = nil;
                const auto wr = [batch.fence gmWaitForGeneration:batch.syncValue
                                                       timeoutMS:gm::native::mtl::kDefaultSyncWaitTimeoutMS
                                                           error:&waitErr];
                if (wr != gm::native::mtl::EventWaitResult::Satisfied) {
                    NSError *ret = waitErr ?: gm::native::mtl::make_native_objc_error(4, @"fence wait failed");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::SampleTimestamp) {
            /* Planning put a compute batch behind it. */
            pendingBeforeCompute.push_back({batch.counterBuffer, batch.sampleIndex, batch.tsDstGpuVA,
                                            batch.tsInvL2});
        }
    }

    if (NSError *he = flushPendingHostWaits()) {
        poisonAllRemaining(work.size(), he);
        return he;
    }
    if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
        poisonAllRemaining(work.size(), ke);
        return ke;
    }

    return nil;
}

- (void)gmPoisonRemainingSignalsIn:(const std::vector<gm::native::mtl::ExecBatch> &)work
                        afterIndex:(size_t)idx
                             error:(NSError *)err {
    NSString *reason = err.localizedDescription ?: @"prior batch failed";
    for (size_t j = idx; j < work.size(); ++j) {
        if (work[j].kind == gm::native::mtl::ExecBatchKind::SignalEvent && work[j].event) {
            [work[j].event gmPoisonWithReason:reason];
        } else if (work[j].kind == gm::native::mtl::ExecBatchKind::SignalFence && work[j].fence) {
            [work[j].fence gmPoisonWithReason:reason];
        }
    }
}

static bool cached_commit_hold_env_ready() {
    static bool s_ready = false;
    static dispatch_once_t s_once;
    dispatch_once(&s_once, ^{
        const bool isWs = gm::native::mtl::is_current_process_window_server();
        s_ready = gm::native::native_commit_hold_ready(
            isWs, std::getenv(gm::native::kNativeCommitHoldEnvVar));
    });
    return s_ready;
}

- (void)commitAndHold {
    [self commit];
}

- (void)commit {
    NSError *immediateErr = nil;
    GarnetNativeCommandQueue *queue = self.commandQueue;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_committed) {
            return;
        }
        _committed = YES;
        if (_activeEncoder != nil) {
            immediateErr = gm::native::mtl::make_native_objc_error(
                4, @"commit called while a command encoder is still active");
        } else if (_encodeError) {
            immediateErr = _encodeError;
        } else if (!queue) {
            immediateErr = gm::native::mtl::make_native_objc_error(
                4, @"commandQueue released before commit");
        } else {
            _status = MTLCommandBufferStatusCommitted;
            _kernelStartTime.store(CACurrentMediaTime());
        }
    }

    if (immediateErr) {
        [self gmFinishWithError:immediateErr];
        return;
    }

    /* Retain committed residency-set snapshots until GPU retirement; fail on aliasable entries. */
    {
        NSMutableArray<GarnetNativeResidencySet *> *allSets = [NSMutableArray array];
        NSArray<GarnetNativeResidencySet *> *qSets = [queue gmResidencySetsSnapshot];
        if (qSets.count) [allSets addObjectsFromArray:qSets];
        if (_residencySets) {
            @synchronized (_residencySets) {
                if (_residencySets.count) [allSets addObjectsFromArray:_residencySets.allObjects];
            }
        }
        std::vector<id> extraRetain;
        for (GarnetNativeResidencySet *rs in allSets) {
            NSArray *snap = [rs gmSnapshot];
            if (!snap) {
                [self gmFinishWithError:gm::native::mtl::make_native_objc_error(
                    5, @"residency set contains aliasable allocation at commit")];
                return;
            }
            for (id obj in snap) {
                extraRetain.push_back(obj);
                if ([obj isKindOfClass:GarnetNativeHeap.class]) {
                    for (id child in [(GarnetNativeHeap *)obj gmLiveChildren]) {
                        extraRetain.push_back(child);
                    }
                }
            }
        }
        if (!extraRetain.empty()) {
            std::lock_guard<std::mutex> lock(_stateMutex);
            _inFlightRetainedObjects.insert(_inFlightRetainedObjects.end(),
                                             extraRetain.begin(), extraRetain.end());
        }
    }

    /* Flush staged CPU stores once at CB submit boundary and bind slices to one monotonic CB gen. */
    gm::native::flush_write_combined_store_fence();
    if (_core) {
        std::vector<uint64_t> sliceTickets;
        {
            std::lock_guard<std::mutex> lock(_stateMutex);
            sliceTickets = _transientSliceTickets;
        }
        if (!sliceTickets.empty()) {
            std::lock_guard<std::mutex> sLock(_core->stagingMutex);
            const uint64_t gen = _core->stagingGenTracker.alloc_gen();
            for (uint64_t tid : sliceTickets) {
                _core->stagingRing.mark_submitted(tid, gen);
            }
            std::lock_guard<std::mutex> lock(_stateMutex);
            _stagingSubmitGen = gen;
        }
    }

    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        std::unordered_set<const void *> *refs = &_committedRefs;
        _opaqueRefs = [self gmForEachRecordedResource:^(const void *r) {
            refs->insert(r);
        }];
    }

    gm::native::CommitAndHoldInput holdIn{};
    holdIn.env_hold_allowed = cached_commit_hold_env_ready();
    holdIn.has_queue = (queue != nil);
    holdIn.is_metal4 = false;
    /* Sample queue in-flight state before taking _stateMutex to keep lock order _seqMutex -> _stateMutex. */
    const bool hasQueueInFlight = queue ? ([queue gmHasWorkInFlight] != NO) : false;
    bool canFastpathEmpty = false;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        holdIn.has_present_drawables = !_pendingDrawables.empty();
        holdIn.has_scheduled_handlers = !_scheduledHandlers.empty();
        holdIn.has_completed_handlers = !_completedHandlers.empty();
        holdIn.already_held = (_holdCbId != 0ull);
        holdIn.has_ios_writes = (_hasIoSurfaceWrite != NO);
        bool hasUnsatisfiedWait = false;
        for (const auto &b : _batches) {
            if (b.kind == gm::native::mtl::ExecBatchKind::SignalEvent ||
                b.kind == gm::native::mtl::ExecBatchKind::SignalFence) {
                holdIn.has_event_segments = true;
                holdIn.has_pending_signals = true;
            } else if (b.kind == gm::native::mtl::ExecBatchKind::WaitEvent ||
                       b.kind == gm::native::mtl::ExecBatchKind::WaitFence) {
                holdIn.has_event_segments = true;
                holdIn.has_pending_waits = true;
                hasUnsatisfiedWait = true;
            } else if (b.kind == gm::native::mtl::ExecBatchKind::Compute) {
                for (const auto &d : b.dispatches) {
                    for (GarnetNativeTexture *t : d.writtenTextures) {
                        if (t && [t gmHasIoSurface]) {
                            holdIn.has_ios_writes = true;
                            break;
                        }
                    }
                    if (holdIn.has_ios_writes) break;
                }
            }
            if (!holdIn.has_ios_writes) {
                for (const auto &s : b.surfaces) {
                    if (s.second && s.first && [s.first gmHasIoSurface]) {
                        holdIn.has_ios_writes = true;
                        break;
                    }
                }
            }
        }
        const bool hasHandlers = (!_scheduledHandlers.empty() || !_completedHandlers.empty());
        canFastpathEmpty = gm::native::native_cb_can_fastpath_empty(
            !_batches.empty(), !_pendingDrawables.empty(),
            !_postRetireCallbacks.empty(), hasUnsatisfiedWait,
            hasQueueInFlight, hasHandlers);
    }
    if (canFastpathEmpty) {
        [self gmFireScheduledHandlers];
        [self gmFinishWithError:nil];
        return;
    }
    if (gm::native::commit_and_hold_can_defer(holdIn) &&
        [queue gmTryHoldCommandBuffer:self input:holdIn]) {
        return;
    }
    [queue gmFlushAndEnqueueImmediate:self];
}

- (void)gmEnqueueOnExecQueue:(dispatch_queue_t)execQueue {
    GarnetNativeCommandBuffer *strongSelf = self;
    GarnetNativeCommandQueue *queue = self.commandQueue;
    if (queue) {
        [queue gmBeginInFlightCB];
    }
    dispatch_queue_t retireQueue = queue ? [queue gmRetireQueue]
                                         : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    dispatch_async(execQueue, ^{
        gm::native::mtl::PendingAsyncCompletion pending;
        NSError *submitErr = [strongSelf gmSubmitBatches:pending];
        if (submitErr) {
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmFinishWithError:waitErr ?: submitErr];
            if (queue) [queue gmEndInFlightCB];
            return;
        }

        const double submitted = CACurrentMediaTime();
        strongSelf->_kernelEndTime.store(submitted);
        strongSelf->_gpuStartTime.store(submitted);

        /* Keep scheduled handlers non-blocking when every written IOSurface on the CB is
         * ioaccel_vram and succeeded submit-time PUBLISH_WRITE with a kernel timeline syncobj. */
        const BOOL scheduleAtRetire =
            gm::native::should_defer_scheduled_until_retire(
                pending.hasUnpublishedIoSurfaceWrite,
                !pending.iosurfaceWriteSyncTextures.empty()) ? YES : NO;
        /* Mark Scheduled & invoke scheduledHandlers strictly once all WaitEvents
         * are satisfied and work is submitted to UMQ/timeline (before GPU completion). */
        if (!scheduleAtRetire) {
            [strongSelf gmFireScheduledHandlers];
        }

        const bool forceSync = gm::native::native_sync_submit_enabled();
        if (forceSync) {
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmRunPostRetireCallbacks:(waitErr == nil && !strongSelf->_retirementUnconfirmed)];
            [strongSelf gmFinalizeCompletionSignals:pending error:waitErr];
            [strongSelf gmFinishWithError:waitErr];
            if (queue) [queue gmEndInFlightCB];
            return;
        }

        /* Always route completion onto per-queue FIFO serial retireQueue (even when
         * pending.tickets is empty) so later CBs never overtake earlier in-flight CBs. */
        dispatch_async(retireQueue, ^{
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmRunPostRetireCallbacks:(waitErr == nil && !strongSelf->_retirementUnconfirmed)];
            [strongSelf gmFinalizeCompletionSignals:pending error:waitErr];
            [strongSelf gmFinishWithError:waitErr];
            if (queue) [queue gmEndInFlightCB];
        });
    });
}

- (void)waitUntilScheduled {
    [self gmFlushIfHeld];
    std::unique_lock<std::mutex> lock(_stateMutex);
    if (!_committed) {
        return;
    }
    /* The scheduled handlers have run by then, except when one of them is what is asking. */
    const auto me = std::this_thread::get_id();
    _stateCV.wait(lock, [&]() {
        return _completed || (_scheduled && (_schedulingThread == std::thread::id{} || _schedulingThread == me));
    });
}

- (void)waitUntilCompleted {
    [self gmFlushIfHeld];
    std::unique_lock<std::mutex> lock(_stateMutex);
    if (!_committed) {
        return;
    }
    _stateCV.wait(lock, [&]() { return _completed; });
}

- (void)addScheduledHandler:(void (^)(id commandBuffer))block {
    if (!block) {
        return;
    }
    [self gmFlushIfHeld];
    void (^copyBlock)(id) = [block copy];
    bool alreadyScheduled = false;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_scheduled || _completed) {
            alreadyScheduled = true;
        } else {
            _scheduledHandlers.push_back(copyBlock);
        }
    }
    if (alreadyScheduled) {
        copyBlock(self);
    }
}

- (void)addCompletedHandler:(void (^)(id commandBuffer))block {
    if (!block) {
        return;
    }
    [self gmFlushIfHeld];
    void (^copyBlock)(id) = [block copy];
    bool alreadyDone = false;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_completed) {
            alreadyDone = true;
        } else {
            _completedHandlers.push_back(copyBlock);
        }
    }
    if (alreadyDone) {
        copyBlock(self);
    }
}

- (void)useResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    [self useResidencySets:&value count:1];
}

- (void)useResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    NSMutableSet<GarnetNativeResidencySet *> *sets = nil;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (!_residencySets) _residencySets = [NSMutableSet set];
        sets = _residencySets;
    }
    gmChangeResidencySets(sets, self.device, residencySets, count, true);
}

@end

namespace gm::native::mtl {

static bool gm_any_command_buffer_uses(const void *root, bool committedOnly) {
    for (const void *p : g_liveCommandBuffers) {
        __unsafe_unretained GarnetNativeCommandBuffer *cb = (__bridge GarnetNativeCommandBuffer *)p;
        if ([cb gmUsesResource:root committedOnly:committedOnly]) return true;
    }
    return false;
}

bool resource_in_use(id resource) {
    std::lock_guard<std::mutex> lock(g_liveMutex);
    return gm_any_command_buffer_uses(gm_resource_root(resource), false);
}

void resource_wait_until_unused(id resource) {
    const void *root = gm_resource_root(resource);
    std::unique_lock<std::mutex> lock(g_liveMutex);
    /* Uncommitted command buffers are excluded: waiting on one would never return. */
    while (gm_any_command_buffer_uses(root, true)) {
        g_liveCV.wait_for(lock, std::chrono::milliseconds(10));
    }
}

} // namespace gm::native::mtl
