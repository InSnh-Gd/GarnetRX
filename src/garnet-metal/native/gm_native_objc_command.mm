/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_command.mm - Pure-native Objective-C++ Metal command queue and
 * command buffer implementations over NativeComputeRunner and NativeGfxRunner.
 */
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_counters.h"
#import "gm_native_objc_drawable.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_residency.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_texture.h"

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

struct PendingGpuTicket {
    bool     isSdma = false;
    uint64_t seqno = 0ull;
};

struct PendingAsyncCompletion {
    std::vector<PendingGpuTicket> tickets;
    std::vector<GarnetNativeEvent *> kernelSignaledEvents;
    std::vector<std::pair<GarnetNativeEvent *, uint64_t>> hostSignalEvents;
    std::vector<std::pair<GarnetNativeFence *, uint64_t>> hostSignalFences;
    uint64_t timeoutNS = 10000000000ull;
};

struct BlitCopyItem {
    GarnetNativeBuffer *srcBuf = nil;
    GarnetNativeBuffer *dstBuf = nil;
    uint64_t srcVA = 0ull;
    uint64_t dstVA = 0ull;
    uint64_t size = 0ull;
};

struct BlitFillItem {
    GarnetNativeBuffer *dstBuf = nil;
    uint64_t dstVA = 0ull;
    uint64_t size = 0ull;
    uint8_t value = 0u;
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
    ComputeBarrier = 8,
    SampleTimestamp = 9,
};

struct PendingDrawable {
    id drawable = nil;
    CFTimeInterval presentTime = 0.0;
};

struct ExecBatch {
    ExecBatchKind kind = ExecBatchKind::Compute;
    std::vector<ComputeDispatchItem> dispatches;
    std::vector<BlitCopyItem> copies;
    std::vector<BlitFillItem> fills;
    NSError * _Nullable (^externalBlock)(void) = nil;
    GarnetNativeEvent *event = nil;
    GarnetNativeFence *fence = nil;
    GarnetNativeCounterSampleBuffer *counterBuffer = nil;
    NSUInteger sampleIndex = 0u;
    uint64_t tsDstGpuVA = 0ull;
    bool tsInvL2 = false;
    uint64_t syncValue = 0ull;
};

inline constexpr uint64_t kDefaultSyncWaitTimeoutMS = 10000ull;

} // namespace gm::native::mtl

/* -------------------------------------------------------------------------
 * GarnetNativeCommandQueue
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeCommandQueue {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    dispatch_queue_t _execQueue;
    NSUInteger _maxCount;
    std::mutex _seqMutex;
    uint64_t _lastComputeSeq;
    uint64_t _lastSdmaSeq;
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
    _nextHoldCbId = 1ull;
    _holdTimer = nil;
    _residencySets = [NSMutableSet set];
    _execQueue = dispatch_queue_create("org.garnet.metal.native.queue", DISPATCH_QUEUE_SERIAL);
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
}

- (BOOL)gmTryHoldCommandBuffer:(GarnetNativeCommandBuffer *)cb
                         input:(const gm::native::CommitAndHoldInput &)input {
    if (!cb) {
        return NO;
    }
    const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    std::lock_guard<std::mutex> lock(_seqMutex);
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
    return [[GarnetNativeCommandBuffer alloc] initWithCore:_core device:dev queue:self];
}

- (nullable id)commandBufferWithUnretainedReferences {
    /* Retain safely under ARC to avoid dangling GPU references. */
    return [self commandBuffer];
}

- (dispatch_queue_t)gmExecQueue {
    return _execQueue;
}

- (uint64_t)gmLastComputeSeq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return _lastComputeSeq;
}

- (void)gmSetLastComputeSeq:(uint64_t)seq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    _lastComputeSeq = seq;
}

- (uint64_t)gmLastSdmaSeq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return _lastSdmaSeq;
}

- (void)gmSetLastSdmaSeq:(uint64_t)seq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    _lastSdmaSeq = seq;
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
    BOOL _completed;
    __weak id _activeEncoder;
    std::vector<gm::native::mtl::ExecBatch> _batches;
    std::vector<gm::native::mtl::PendingDrawable> _pendingDrawables;
    std::vector<gm::native::NativeBuffer> _transientBuffers;
    std::vector<uint64_t> _transientSliceTickets;
    uint64_t _stagingSubmitGen;
    std::vector<id> _inFlightRetainedObjects;
    std::vector<void (^)(id)> _completedHandlers;
    uint32_t _wmmaDispatchCount;
    NSMutableSet<GarnetNativeResidencySet *> *_residencySets;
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
    return self;
}

- (void)dealloc {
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
    std::lock_guard<std::mutex> lock(_stateMutex);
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

- (void)gmAppendSignalFence:(id)fence generation:(uint64_t)gen {
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]] || gen == 0ull) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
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
    if (_committed || !sampleBuffer ||
        ![sampleBuffer isKindOfClass:[GarnetNativeCounterSampleBuffer class]] ||
        dstGpuVA == 0ull) {
        return;
    }
    _inFlightRetainedObjects.push_back(sampleBuffer);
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

- (void)gmAppendComputeBarrier {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().kind != gm::native::mtl::ExecBatchKind::Compute) return;
    _batches.emplace_back().kind = gm::native::mtl::ExecBatchKind::ComputeBarrier;
}

- (void)gmAppendComputeDispatch:(gm::native::mtl::ComputeDispatchItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().kind != gm::native::mtl::ExecBatchKind::Compute) {
        gm::native::mtl::ExecBatch batch;
        batch.kind = gm::native::mtl::ExecBatchKind::Compute;
        _batches.push_back(std::move(batch));
    }
    _batches.back().dispatches.push_back(std::move(item));
}

- (void)gmAppendBlitCopy:(gm::native::mtl::BlitCopyItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().kind != gm::native::mtl::ExecBatchKind::BlitCopy) {
        gm::native::mtl::ExecBatch batch;
        batch.kind = gm::native::mtl::ExecBatchKind::BlitCopy;
        _batches.push_back(std::move(batch));
    }
    _batches.back().copies.push_back(std::move(item));
}

- (void)gmAppendBlitFill:(gm::native::mtl::BlitFillItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().kind != gm::native::mtl::ExecBatchKind::BlitFill) {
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

- (void)gmMarkRetirementUnconfirmed {
    _retirementUnconfirmed = YES;
}

- (void)gmFinishWithError:(nullable NSError *)err {
    std::vector<void (^)(id)> handlers;
    std::vector<gm::native::mtl::PendingDrawable> drawables;
    std::vector<gm::native::mtl::ExecBatch> leftover;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _error = err;
        _status = err ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
        _scheduled = YES;
        leftover.swap(_batches);
        drawables.swap(_pendingDrawables);
    }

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
     * so callers see synced IOSurface bytes and presented state (M5 render invariant). */
    if (!err) {
        for (const auto &pd : drawables) {
            if (!pd.drawable) continue;
            if ([pd.drawable isKindOfClass:[GarnetNativeDrawable class]]) {
                GarnetNativeDrawable *gd = static_cast<GarnetNativeDrawable *>(pd.drawable);
                [gd gmCompletePresentAtTime:(pd.presentTime > 0.0) ? pd.presentTime : CACurrentMediaTime()];
            } else if ([pd.drawable respondsToSelector:@selector(present)]) {
                [pd.drawable present];
            }
        }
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

- (NSError * _Nullable)gmWaitTickets:(const std::vector<gm::native::mtl::PendingGpuTicket> &)tickets
                           timeoutNS:(uint64_t)timeoutNS {
    if (tickets.empty()) return nil;
    if (!_core || !_core->runner) {
        _retirementUnconfirmed = YES;
        return gm::native::mtl::make_native_objc_error(4, @"runner unavailable while retiring GPU work");
    }
    for (const auto &t : tickets) {
        std::string werr;
        /* Never hold _core->runnerMutex across GPU waits so pipelined submits cannot deadlock. */
        const bool ok = t.isSdma ? _core->runner->wait_sdma_seqno(t.seqno, timeoutNS, werr)
                                 : _core->runner->wait_seqno(t.seqno, timeoutNS, werr);
        if (!ok) {
            _retirementUnconfirmed = YES;
            return gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"async %s wait failed: %s",
                                              t.isSdma ? "SDMA" : "compute", werr.c_str()]);
        }
    }
    return nil;
}

- (void)gmFinalizeCompletionSignals:(const gm::native::mtl::PendingAsyncCompletion &)pending
                              error:(nullable NSError *)err {
    if (err) {
        NSString *reason = err.localizedDescription ?: @"command buffer failed";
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
    std::vector<std::pair<GarnetNativeEvent *, uint64_t>> pendingHostWaits;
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

    auto recordTicket = [&](bool sdma, uint64_t seq, gm::native::NativeSubmitResult &result) {
        // A synchronous wait can fail after submission has returned a ticket.
        if (seq) {
            outPending.tickets.push_back({sdma, seq});
        } else if (result.ok) {
            _retirementUnconfirmed = YES;
            result.ok = false;
            result.error = "missing GPU retirement ticket";
        }
    };

    auto poisonAllRemaining = [&](size_t idx, NSError *err) {
        NSString *reason = err.localizedDescription ?: @"prior batch failed";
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
                                           timeoutMS:gm::native::mtl::kDefaultSyncWaitTimeoutMS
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
        if (!werr) {
            [self gmFinalizeCompletionSignals:outPending error:nil];
        }
        outPending.tickets.clear();
        outPending.kernelSignaledEvents.clear();
        outPending.hostSignalEvents.clear();
        outPending.hostSignalFences.clear();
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

    for (size_t batchIdx = 0; batchIdx < work.size(); ++batchIdx) {
        const auto &batch = work[batchIdx];
        if (batch.kind == gm::native::mtl::ExecBatchKind::WaitEvent) {
            if (batch.event) {
                retainObj(batch.event);
                if (hasKernelTimelineDag &&
                    [batch.event gmBindKernelTimeline:tlOps roPage:tlRoPage error:nil]) {
                    gm::native::NativeTimelineEvent *ke = [batch.event gmKernelTimelineEvent];
                    if (ke) {
                        pendingKernelWaits.push_back({ke, batch.syncValue, 0u});
                        continue;
                    }
                }
                pendingHostWaits.push_back({batch.event, batch.syncValue});
            }
            continue;
        }

        if (batch.kind == gm::native::mtl::ExecBatchKind::SignalEvent) {
            if (batch.event) {
                retainObj(batch.event);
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
                    outPending.hostSignalEvents.push_back({batch.event, batch.syncValue});
                }
            }
            continue;
        }

        if (batch.kind == gm::native::mtl::ExecBatchKind::Compute) {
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
            /* Preserve same-queue SDMA -> Compute ordering without blocking unrelated queues. */
            if (queue) {
                const uint64_t prevSdma = [queue gmLastSdmaSeq];
                if (prevSdma != 0ull) {
                    std::string serr;
                    if (!_core->runner->wait_sdma_seqno(prevSdma, outPending.timeoutNS, serr)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"SDMA->Compute barrier failed: %s", serr.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    [queue gmSetLastSdmaSeq:0ull];
                }
            }

            std::vector<gm::native::NativeCompiledKernel> kernels;
            std::vector<gm::native::NativeCompiledKernel> partialKernels;
            std::vector<uint8_t> hasPartial(batch.dispatches.size(), 0u);
            kernels.resize(batch.dispatches.size());
            partialKernels.resize(batch.dispatches.size());
            bool anyPartial = false;
            std::vector<GarnetNativeSparseTexture *> sparseTextures;

            for (size_t i = 0; i < batch.dispatches.size(); ++i) {
                const auto &item = batch.dispatches[i];
                retainObj(item.pipeline);
                for (GarnetNativeBuffer *rb : item.retainedBuffers) {
                    retainObj(rb);
                }
                for (GarnetNativeTexture *tex : item.textures) {
                    if ([tex isAliasable] || [tex.parentTexture isAliasable]) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(5, @"compute texture became aliasable");
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    retainObj(tex);
                }
                for (auto tex : item.sparseTextures) {
                    sparseTextures.push_back(tex);
                    retainObj(tex);
                }
                if (item.hasPrebuiltKernel) {
                    kernels[i] = item.prebuiltKernel;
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
                if (item.useDispatchThreads && item.isNonUniform) {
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
                spec.dynamic_lds_bytes = item.dynamicLdsBytes;
                spec.buffer_vas = item.bufferVAs;
                spec.buffer_access_flags = item.bufferAccessFlags;
                spec.buffer_ranges = item.bufferRanges;
                specs.push_back(std::move(spec));
            }

            gm::native::NativeSubmitOptions opts;
            opts.partial_tg_override = anyPartial ? 1 : -1;
            // The runner tracks buffer VAs only. Preserve RAW/WAW ordering for
            // image views with the conservative per-dispatch cache barrier.
            if (std::any_of(specs.begin(), specs.end(), [](const auto &d) { return d.custom_stage_table_va != 0; }))
                opts.hazard_track_override = 0;
            opts.waits.swap(computeKernelWaits);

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
                if (tsB.counterBuffer && tsB.tsDstGpuVA != 0ull) {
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
                if (![fs.csb gmPrepareSlotForSample:fs.sampleIndex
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

            gm::native::NativeSubmitResult res;
            uint64_t seq = 0ull;
            auto submit = [&]() {
                std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                return _core->runner->run_dispatches_async(specs, opts, seq);
            };
            res = sparseTextures.empty() ? submit() :
                gm::native::mtl::submit_sparse_images(sparseTextures, submit, seq);
            recordTicket(false, seq, res);
            if (!res.ok) {
                NSError *ret = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"UMQ dispatch failed: %s", res.error.c_str()]);
                poisonAllRemaining(batchIdx, ret);
                return ret;
            }
            for (const auto &fs : fusedSamples) {
                [fs.csb gmMarkSlotSampled:fs.sampleIndex retireSeq:seq];
            }
            if (queue) {
                [queue gmSetLastComputeSeq:seq];
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::BlitCopy) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            /* Preserve same-queue Compute -> SDMA ordering. */
            if (queue) {
                const uint64_t prevComp = [queue gmLastComputeSeq];
                if (prevComp != 0ull) {
                    std::string cerr;
                    if (!_core->runner->wait_seqno(prevComp, outPending.timeoutNS, cerr)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"Compute->SDMA barrier failed: %s", cerr.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    [queue gmSetLastComputeSeq:0ull];
                }
            }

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
                        uint64_t seq = 0ull;
                        gm::native::NativeSubmitResult res;
                        {
                            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                            res = _core->runner->run_sdma_copies_async(sdmaOps, outPending.timeoutNS, seq);
                        }
                        recordTicket(true, seq, res);
                        if (!res.ok) {
                            NSError *ret = gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"SDMA copy failed: %s", res.error.c_str()]);
                            poisonAllRemaining(batchIdx, ret);
                            return ret;
                        }
                        if (queue) [queue gmSetLastSdmaSeq:seq];
                        sdmaOps.clear();
                    }
                }
            }
            if (!sdmaOps.empty()) {
                uint64_t seq = 0ull;
                gm::native::NativeSubmitResult res;
                {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    res = _core->runner->run_sdma_copies_async(sdmaOps, outPending.timeoutNS, seq);
                }
                recordTicket(true, seq, res);
                if (!res.ok) {
                    NSError *ret = gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"SDMA copy failed: %s", res.error.c_str()]);
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                if (queue) [queue gmSetLastSdmaSeq:seq];
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::BlitFill) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            if (queue) {
                const uint64_t prevComp = [queue gmLastComputeSeq];
                if (prevComp != 0ull) {
                    std::string cerr;
                    if (!_core->runner->wait_seqno(prevComp, outPending.timeoutNS, cerr)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"Compute->SDMA barrier failed: %s", cerr.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    [queue gmSetLastComputeSeq:0ull];
                }
            }

            for (const auto &f : batch.fills) {
                retainObj(f.dstBuf);
                const uint64_t patBytes = gm::native::mtl::choose_fill_pattern_bytes(f.size);
                gm::native::NativeBuffer patBO = {};
                std::string err;
                {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    if (!_core->runner->alloc_buffer(patBytes, false, patBO, err)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"fillBuffer pattern alloc failed: %s",
                                                          err.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                }
                if (!patBO.cpu) {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    _core->runner->free_buffer(patBO);
                    NSError *ret = gm::native::mtl::make_native_objc_error(
                        4, @"fillBuffer pattern buffer not CPU-mapped");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                std::memset(patBO.cpu, f.value, static_cast<size_t>(patBytes));
                __atomic_thread_fence(__ATOMIC_RELEASE);

                /* Retain pattern BO until gmFinishWithError: strictly AFTER GPU completion. */
                {
                    std::lock_guard<std::mutex> lock(_stateMutex);
                    _transientBuffers.push_back(patBO);
                }

                std::vector<gm::native::mtl::SdmaCopyChunk> chunks;
                const auto pst = gm::native::mtl::plan_fill_chunks(
                    f.dstVA, patBO.gpu_va, f.size, patBytes, chunks, err);
                if (pst != gm::native::mtl::MtlStatus::Ok) {
                    NSError *ret = gm::native::mtl::make_native_objc_error(
                        gm::native::objc_detail::status_to_err_code(pst),
                        [NSString stringWithUTF8String:err.c_str()]);
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }

                std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> sdmaOps;
                for (size_t i = 0; i < chunks.size(); ++i) {
                    sdmaOps.push_back({chunks[i].src_va, chunks[i].dst_va, chunks[i].byte_count});
                    if (sdmaOps.size() >= gm::native::mtl::kMaxSdmaCopiesPerBatch ||
                        i + 1u == chunks.size()) {
                        uint64_t seq = 0ull;
                        gm::native::NativeSubmitResult res;
                        {
                            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                            res = _core->runner->run_sdma_copies_async(sdmaOps, outPending.timeoutNS, seq);
                        }
                        sdmaOps.clear();
                        recordTicket(true, seq, res);
                        if (!res.ok) {
                            NSError *ret = gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"SDMA fill copy failed: %s",
                                                              res.error.c_str()]);
                            poisonAllRemaining(batchIdx, ret);
                            return ret;
                        }
                        if (queue) [queue gmSetLastSdmaSeq:seq];
                    }
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::External ||
                   batch.kind == gm::native::mtl::ExecBatchKind::ComputeBarrier) {
            // End the IB, drain its tickets and start the next IB with full cache invalidation.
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
                if (outPending.tickets.empty()) {
                    [batch.fence gmMarkCompletedGeneration:batch.syncValue];
                } else {
                    outPending.hostSignalFences.push_back({batch.fence, batch.syncValue});
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::WaitFence) {
            if (batch.fence) {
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
            if (!batch.counterBuffer || batch.tsDstGpuVA == 0ull) {
                continue;
            }
            retainObj(batch.counterBuffer);
            /* Fuse contiguous SampleTimestamp batches into an immediately following Compute batch. */
            size_t look = batchIdx;
            while (look < work.size() &&
                   work[look].kind == gm::native::mtl::ExecBatchKind::SampleTimestamp) {
                ++look;
            }
            if (look < work.size() &&
                work[look].kind == gm::native::mtl::ExecBatchKind::Compute) {
                pendingBeforeCompute.push_back({batch.counterBuffer, batch.sampleIndex,
                                                batch.tsDstGpuVA, batch.tsInvL2});
                continue;
            }
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            if (queue) {
                const uint64_t prevSdma = [queue gmLastSdmaSeq];
                if (prevSdma != 0ull) {
                    std::string serr;
                    if (!_core->runner->wait_sdma_seqno(prevSdma, outPending.timeoutNS, serr)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"SDMA->Timestamp barrier failed: %s", serr.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    [queue gmSetLastSdmaSeq:0ull];
                }
            }
            NSError *prepErr = nil;
            if (![batch.counterBuffer gmPrepareSlotForSample:batch.sampleIndex
                                                   timeoutNS:outPending.timeoutNS
                                                       error:&prepErr]) {
                NSError *ret = prepErr ?: gm::native::mtl::make_native_objc_error(
                    4, @"failed to prepare timestamp slot");
                poisonAllRemaining(batchIdx, ret);
                return ret;
            }
            uint64_t seq = 0ull;
            gm::native::NativeSubmitResult res;
            {
                std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                res = _core->runner->submit_timestamp_write_async(
                    batch.tsDstGpuVA, batch.tsInvL2, outPending.timeoutNS, seq);
            }
            recordTicket(false, seq, res);
            if (!res.ok) {
                NSError *ret = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"timestamp RELEASE_MEM failed: %s", res.error.c_str()]);
                poisonAllRemaining(batchIdx, ret);
                return ret;
            }
            [batch.counterBuffer gmMarkSlotSampled:batch.sampleIndex retireSeq:seq];
            if (queue) {
                [queue gmSetLastComputeSeq:seq];
            }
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

    gm::native::CommitAndHoldInput holdIn{};
    const char *holdEnv = std::getenv("GARNET_NATIVE_COMMIT_HOLD");
    holdIn.env_hold_allowed = (holdEnv != nullptr && holdEnv[0] == '1' && holdEnv[1] == '\0');
    holdIn.has_queue = (queue != nil);
    holdIn.is_metal4 = false;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        holdIn.has_present_drawables = !_pendingDrawables.empty();
        /* GarnetNativeCommandBuffer does not currently implement addScheduledHandler:. */
        holdIn.has_scheduled_handlers = false;
        holdIn.has_completed_handlers = !_completedHandlers.empty();
        holdIn.already_held = (_holdCbId != 0ull);
        for (const auto &b : _batches) {
            if (b.kind == gm::native::mtl::ExecBatchKind::SignalEvent ||
                b.kind == gm::native::mtl::ExecBatchKind::SignalFence) {
                holdIn.has_event_segments = true;
                holdIn.has_pending_signals = true;
            } else if (b.kind == gm::native::mtl::ExecBatchKind::WaitEvent ||
                       b.kind == gm::native::mtl::ExecBatchKind::WaitFence) {
                holdIn.has_event_segments = true;
                holdIn.has_pending_waits = true;
            } else if (b.kind == gm::native::mtl::ExecBatchKind::External) {
                /* Conservatively avoid deferring render/IOSurface/RT external batches. */
                holdIn.has_ios_writes = true;
            }
        }
    }
    if (gm::native::commit_and_hold_can_defer(holdIn) &&
        [queue gmTryHoldCommandBuffer:self input:holdIn]) {
        return;
    }
    [queue gmFlushAndEnqueueImmediate:self];
}

- (void)gmEnqueueOnExecQueue:(dispatch_queue_t)execQueue {
    GarnetNativeCommandBuffer *strongSelf = self;
    dispatch_async(execQueue, ^{
        gm::native::mtl::PendingAsyncCompletion pending;
        NSError *submitErr = [strongSelf gmSubmitBatches:pending];
        if (submitErr) {
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmFinishWithError:waitErr ?: submitErr];
            return;
        }

        /* Mark Scheduled strictly once submitted to UMQ/timeline (before GPU completion). */
        {
            std::lock_guard<std::mutex> lock(strongSelf->_stateMutex);
            strongSelf->_scheduled = YES;
            strongSelf->_status = MTLCommandBufferStatusScheduled;
        }
        strongSelf->_stateCV.notify_all();

        const bool forceSync = gm::native::native_sync_submit_enabled();
        if (pending.tickets.empty() || forceSync) {
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmFinalizeCompletionSignals:pending error:waitErr];
            [strongSelf gmFinishWithError:waitErr];
            return;
        }

        /* Decouple GPU completion polling off _execQueue so subsequent commits pipeline freely. */
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmFinalizeCompletionSignals:pending error:waitErr];
            [strongSelf gmFinishWithError:waitErr];
        });
    });
}

- (void)waitUntilScheduled {
    [self gmFlushIfHeld];
    std::unique_lock<std::mutex> lock(_stateMutex);
    if (!_committed) {
        return;
    }
    _stateCV.wait(lock, [&]() { return _scheduled || _completed; });
}

- (void)waitUntilCompleted {
    [self gmFlushIfHeld];
    std::unique_lock<std::mutex> lock(_stateMutex);
    if (!_committed) {
        return;
    }
    _stateCV.wait(lock, [&]() { return _completed; });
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
