#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_resources_internal.h"
#include "garnet_logstate.h"
#endif

#if __has_include(<Metal/MTL4ArgumentTable.h>)
#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4CommitFeedback.h>
#import <Metal/MTL4Counters.h>

#include "garnet_mtl4_pool.h"
#include "garnet_mtl4_counter.h"
#include "garnet_mtl4_enc.h"
#include "garnet_mtl4_ml.h"
#include "garnet_arguments_internal.h"
#include "garnet_sparse_internal.h"
#include <math.h>

static VkResult rdna4_mtl4_arena_begin(rdna4mtl4_pool * _Nonnull pool, VkDevice _Nonnull device,
                                       VkCommandBuffer _Nullable * _Nonnull out) {
    VkResult result = VK_SUCCESS;
    if (pool->used == pool->count) {
        if (pool->count == pool->capacity) {
            size_t capacity = pool->capacity ? pool->capacity * 2 : 4;
            VkCommandBuffer *arena = capacity <= SIZE_MAX / sizeof(*arena) ?
                realloc(pool->arena, capacity * sizeof(*arena)) : NULL;
            if (!arena) result = VK_ERROR_OUT_OF_HOST_MEMORY;
            else {
                pool->arena = arena;
                pool->capacity = capacity;
            }
        }
        if (result == VK_SUCCESS) {
            const VkCommandBufferAllocateInfo info = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = pool->commands,
                .commandBufferCount = 1,
            };
            result = vkAllocateCommandBuffers(device, &info, &pool->arena[pool->count]);
            if (result == VK_SUCCESS) ++pool->count;
        }
    }
    if (result == VK_SUCCESS) {
        const VkCommandBufferBeginInfo info = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        result = vkBeginCommandBuffer(pool->arena[pool->used], &info);
    }
    if (result == VK_SUCCESS) *out = pool->arena[pool->used++];
    return result;
}

NS_ASSUME_NONNULL_BEGIN

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4CommandAllocator : NSObject <MTL4CommandAllocator>
@property (readonly, nonnull) id<MTLDevice> device;
@property (readonly, nullable) NSString *label;
- (nullable instancetype)initWithDevice:(nonnull id<MTLDevice>)device
                             descriptor:(nullable MTL4CommandAllocatorDescriptor *)descriptor;
- (BOOL)rdna4HasComputePool;
- (VkResult)rdna4BeginCommand:(nonnull rdna4mtl4_command *)command;
- (VkResult)rdna4OpenSegment:(nonnull rdna4mtl4_command *)command family:(rdna4mtl4_family)family;
- (VkResult)rdna4BeginAuxiliaryCommandForFamily:(rdna4mtl4_family)family
                                           out:(VkCommandBuffer _Nullable * _Nonnull)out;
- (VkResult)rdna4EndCommand:(nonnull rdna4mtl4_command *)command;
- (BOOL)rdna4Submit:(nonnull rdna4mtl4_command *)command;
- (void)rdna4Unsubmit:(nonnull rdna4mtl4_command *)command;
- (BOOL)rdna4Discard:(nonnull rdna4mtl4_command *)command;
- (BOOL)rdna4Retire:(nonnull rdna4mtl4_command *)command;
@end

@implementation RDNA4MTL4CommandAllocator {
    rdna4mtl4_pool _pool;
    rdna4mtl4_pool _computePool;
}

- (nullable instancetype)initWithDevice:(nonnull id<MTLDevice>)device
                             descriptor:(nullable MTL4CommandAllocatorDescriptor *)descriptor {
    if (!(self = [super init])) return nil;
    if (rdna4mtl4_pool_open(&_pool, RDNA4R.dev, RDNA4R.qfi) != VK_SUCCESS) return nil;
    if (!rdna4_is_ws() && RDNA4R.asyncComputeOn && RDNA4R.computeQ != VK_NULL_HANDLE &&
        RDNA4R.computeQfi != RDNA4R.qfi) {
        if (rdna4mtl4_pool_open(&_computePool, RDNA4R.dev, RDNA4R.computeQfi) != VK_SUCCESS)
            _computePool = (rdna4mtl4_pool){0};
    }
    _device = device;
    _label = [descriptor.label copy];
    return self;
}

- (void)dealloc {
    if (RDNA4R.ok && RDNA4R.dev) {
        if (_computePool.commands) rdna4mtl4_pool_close(&_computePool, RDNA4R.dev);
        if (_pool.commands) rdna4mtl4_pool_close(&_pool, RDNA4R.dev);
    }
}

- (BOOL)rdna4HasComputePool {
    return _computePool.commands != VK_NULL_HANDLE;
}

- (uint64_t)allocatedSize {
    @synchronized (self) { return (_pool.capacity + _computePool.capacity) * sizeof(*_pool.arena); }
}

- (void)reset {
    @synchronized (self) {
        rdna4mtl4_allocator next = _pool.lifecycle;
        if (!rdna4mtl4_allocator_reset(&next))
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 command allocator cannot reset (%d)", VK_NOT_READY];
        VkResult result = vkResetCommandPool(RDNA4R.dev, _pool.commands, 0);
        if (result == VK_SUCCESS && _computePool.commands)
            result = vkResetCommandPool(RDNA4R.dev, _computePool.commands, 0);
        if (result != VK_SUCCESS)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 command allocator cannot reset (%d)", result];
        _pool.lifecycle = next;
        _pool.used = 0;
        _computePool.used = 0;
    }
}

- (VkResult)rdna4BeginCommand:(nonnull rdna4mtl4_command *)command {
    @synchronized (self) {
        rdna4mtl4_command next = *command;
        if (_pool.recording || !rdna4mtl4_command_begin(&next, &_pool.lifecycle)) return VK_NOT_READY;
        *command = next;
        _pool.recording = true;
        return VK_SUCCESS;
    }
}

- (VkResult)rdna4OpenSegment:(nonnull rdna4mtl4_command *)command family:(rdna4mtl4_family)family {
    @synchronized (self) {
        if (command->state != RDNA4MTL4_RECORDING || command->segment_count >= RDNA4MTL4_MAX_SEGMENTS)
            return VK_NOT_READY;
        rdna4mtl4_pool *target = (family == RDNA4MTL4_FAM_COMPUTE && _computePool.commands) ? &_computePool : &_pool;
        const rdna4mtl4_family actual = (target == &_computePool) ? RDNA4MTL4_FAM_COMPUTE : RDNA4MTL4_FAM_GFX;
        VkCommandBuffer vk = VK_NULL_HANDLE;
        const VkResult result = rdna4_mtl4_arena_begin(target, RDNA4R.dev, &vk);
        if (result != VK_SUCCESS) return result;
        command->segments[command->segment_count++] = (rdna4mtl4_segment){.command = vk, .family = actual};
        return VK_SUCCESS;
    }
}

- (VkResult)rdna4BeginAuxiliaryCommandForFamily:(rdna4mtl4_family)family
                                           out:(VkCommandBuffer _Nullable * _Nonnull)out {
    @synchronized (self) {
        if (!_pool.recording) return VK_NOT_READY;
        rdna4mtl4_pool *target = (family == RDNA4MTL4_FAM_COMPUTE && _computePool.commands) ? &_computePool : &_pool;
        return rdna4_mtl4_arena_begin(target, RDNA4R.dev, out);
    }
}

- (VkResult)rdna4EndCommand:(nonnull rdna4mtl4_command *)command {
    @synchronized (self) {
        if (command->state != RDNA4MTL4_RECORDING || !command->segment_count) return VK_NOT_READY;
        const VkCommandBuffer last = command->segments[command->segment_count - 1].command;
        const VkResult result = vkEndCommandBuffer(last);
        if (result == VK_SUCCESS) rdna4mtl4_command_end(command);
        else rdna4mtl4_command_discard(command);
        _pool.recording = false;
        return result;
    }
}

- (BOOL)rdna4Submit:(nonnull rdna4mtl4_command *)command {
    @synchronized (self) { return rdna4mtl4_command_submit(command); }
}

- (void)rdna4Unsubmit:(nonnull rdna4mtl4_command *)command {
    @synchronized (self) {
        --_pool.lifecycle.busy;
        command->state = RDNA4MTL4_EXECUTABLE;
    }
}

- (BOOL)rdna4Discard:(nonnull rdna4mtl4_command *)command {
    @synchronized (self) {
        if (command->state == RDNA4MTL4_RECORDING) _pool.recording = false;
        return rdna4mtl4_command_discard(command);
    }
}

- (BOOL)rdna4Retire:(nonnull rdna4mtl4_command *)command {
    @synchronized (self) { return rdna4mtl4_command_retire(command); }
}
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4CounterHeap : NSObject <MTL4CounterHeap>
@property (copy, atomic, nullable) NSString *label;
@property (readonly) NSUInteger count;
@property (readonly) RDNA4Buffer *buffer;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device count:(NSUInteger)count;
- (void)rdna4ValidateRange:(NSRange)range;
- (void)rdna4Write:(VkCommandBuffer)command index:(NSUInteger)index;
@end

@implementation RDNA4MTL4CounterHeap {
    VkQueryPool _pool;
    PFN_vkCmdWriteTimestamp2 _timestamp;
    PFN_vkCmdCopyQueryPoolResults _copy;
}

- (nullable instancetype)initWithDevice:(id<MTLDevice>)device count:(NSUInteger)count {
    if (!(self = [super init])) return nil;
    _timestamp = (PFN_vkCmdWriteTimestamp2)vkGetDeviceProcAddr(RDNA4R.dev, "vkCmdWriteTimestamp2");
    _copy = (PFN_vkCmdCopyQueryPoolResults)vkGetDeviceProcAddr(RDNA4R.dev, "vkCmdCopyQueryPoolResults");
    if (!RDNA4R.timestampValidBits || !_timestamp || !_copy || !vkCreateQueryPool || !vkDestroyQueryPool ||
        !vkCmdResetQueryPool) return nil;
    _buffer = [[RDNA4Buffer alloc] initWithDevice:device
                                           length:count * sizeof(MTL4TimestampHeapEntry)
                                          options:MTLResourceStorageModeShared | RDNA4_OPT_HOST_CACHED
                                            error:NULL];
    if (![_buffer contents]) return nil;
    const VkQueryPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = (uint32_t)count};
    if (vkCreateQueryPool(RDNA4R.dev, &info, NULL, &_pool) != VK_SUCCESS) return nil;
    _count = count;
    return self;
}

- (void)dealloc { if (_pool && RDNA4R.ok && RDNA4R.dev) vkDestroyQueryPool(RDNA4R.dev, _pool, NULL); }
- (MTL4CounterHeapType)type { return MTL4CounterHeapTypeTimestamp; }
- (void)rdna4ValidateRange:(NSRange)range {
    if (range.location > _count || range.length > _count - range.location)
        [NSException raise:NSRangeException format:@"Metal 4 counter heap range exceeds %lu entries", (unsigned long)_count];
}
- (nullable NSData *)resolveCounterRange:(NSRange)range {
    [self rdna4ValidateRange:range];
    const MTL4TimestampHeapEntry *samples = [_buffer contents];
    return [NSData dataWithBytes:samples + range.location length:range.length * sizeof(*samples)];
}
- (void)invalidateCounterRange:(NSRange)range {
    [self rdna4ValidateRange:range];
    MTL4TimestampHeapEntry *samples = [_buffer contents];
    memset(samples + range.location, 0, range.length * sizeof(*samples));
}
- (void)rdna4Write:(VkCommandBuffer)command index:(NSUInteger)index {
    [self rdna4ValidateRange:NSMakeRange(index, 1)];
    rdna4_full_barrier(command);
    rdna4mtl4_record_timestamp(command, _pool, (uint32_t)index, [_buffer vkBuffer],
        [_buffer rdna4VkOffset] + index * sizeof(MTL4TimestampHeapEntry), _timestamp, _copy);
}
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4CommandBuffer : NSObject <RDNA4MTL4EncoderOwner>
@property (readonly, nonnull) id<MTLDevice> device;
@property (copy, atomic, nullable) NSString *label;
- (nonnull instancetype)initWithDevice:(nonnull id<MTLDevice>)device;
- (void)rdna4BeginWithAllocator:(id<MTL4CommandAllocator>)allocator;
- (void)rdna4BeginWithAllocator:(id<MTL4CommandAllocator>)allocator logState:(nullable RDNA4LogState *)logState;
- (uint32_t)rdna4PrepareSegments:(nonnull rdna4mtl4_segment *)outSegments
                        maxCount:(uint32_t)maxCount
                        retained:(nonnull NSMutableArray *)retained;
- (void)rdna4Unsubmit;
- (nonnull RDNA4MTL4CommandBuffer *)rdna4DetachSubmission;
- (void)rdna4CollectSurfaceIDs:(NSMutableSet<NSNumber *> *)surfaceIDs;
- (VkResult)rdna4CollectExtWaits:(nonnull rdna4mtl4_ext_wait_list *)outWaits;
- (void)rdna4BeginAsyncResSyncCommit;
- (void)rdna4AbortAsyncResSyncCommit;
- (void)rdna4PublishSubmission:(uint64_t)epoch
                 syncobjHandle:(uint32_t)syncobjHandle
                    fenceValue:(uint64_t)fenceValue;
- (void)rdna4Retire:(BOOL)submitted;
- (NSArray<RDNA4FenceCheckpoint *> *)rdna4FenceUpdates;
- (NSArray<RDNA4FenceCheckpoint *> *)rdna4FenceWaits;
- (void)rdna4FailFences:(VkResult)fault;
- (rdna4mtl4_render_chain_entry)rdna4RenderChain;
- (rdna4mtl4_family)rdna4CurrentFamily;
- (nullable RDNA4CommandBuffer *)rdna4SwitchActiveEncoderToGfx:(id<MTL4CommandEncoder>)encoder;
- (NSString *)rdna4LastQueueFamily;
- (NSUInteger)rdna4LastSegmentCount;
@end

@implementation RDNA4MTL4CommandBuffer {
    RDNA4MTL4CommandAllocator *_allocator;
    rdna4mtl4_command _recording;
    rdna4mtl4_render_chain_entry _renderChain;
    NSMutableArray<RDNA4ResidencySet *> *_residency;
    NSMutableArray<NSString *> *_debugGroups;
    NSMutableArray *_resources;
    NSMutableArray<RDNA4CommandBuffer *> *_encoderRecordings;
    RDNA4CommandBuffer *_activeRecording;
    id<MTL4CommandEncoder> _encoder;
    NSUInteger _lastSegmentCount;
    BOOL _lastUsedCompute;
    RDNA4LogState *_logState;
    RDNA4Buffer *_logRingBuf;
    NSMutableArray<RDNA4LogDictionary *> *_logDicts;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device {
    if ((self = [super init])) _device = device;
    return self;
}

- (void)dealloc {
    if (_logState && _logRingBuf) {
        [_logState rdna4FinishRingBuffer:_logRingBuf drain:NO dictionaries:nil];
        _logRingBuf = nil;
        _logState = nil;
        _logDicts = nil;
    }
    [_allocator rdna4Discard:&_recording];
}

- (VkCommandBuffer)rdna4CurrentVk {
    return _recording.segment_count ? _recording.segments[_recording.segment_count - 1].command : VK_NULL_HANDLE;
}

- (rdna4mtl4_family)rdna4CurrentFamily {
    return _recording.segment_count ? _recording.segments[_recording.segment_count - 1].family : RDNA4MTL4_FAM_GFX;
}

- (NSString *)rdna4LastQueueFamily {
    @synchronized (self) { return _lastUsedCompute ? @"mec" : @"gfx"; }
}

- (NSUInteger)rdna4LastSegmentCount {
    @synchronized (self) { return _lastSegmentCount; }
}

- (void)rdna4FinishActiveSegment {
    if (_activeRecording) {
        VkCommandBuffer linearInit = VK_NULL_HANDLE;
        if ([_activeRecording rdna4NeedsMetal4LinearInit]) {
            VkResult initRes = [_allocator rdna4BeginAuxiliaryCommandForFamily:[self rdna4CurrentFamily] out:&linearInit];
            if (initRes != VK_SUCCESS) {
                [_allocator rdna4Discard:&_recording];
                _activeRecording = nil;
                [NSException raise:NSInternalInconsistencyException
                            format:@"Cannot allocate Metal 4 linear IOSurface init command (%d)", initRes];
            }
        }
        if (![_activeRecording rdna4FinishMetal4RecordingWithLinearInit:linearInit]) {
            NSError *error = [_activeRecording rdna4Error];
            [_allocator rdna4Discard:&_recording];
            _activeRecording = nil;
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 recording failed: %@", error.localizedDescription];
        }
        if (linearInit) _recording.segments[_recording.segment_count - 1].linear_init = linearInit;
        _activeRecording = nil;
    } else if (_recording.segment_count) {
        rdna4_host_visibility_barrier([self rdna4CurrentVk]);
    }
}

- (BOOL)rdna4EnsureSegmentForFamily:(rdna4mtl4_family)want withRecording:(BOOL)needRecording {
    if (!_recording.segment_count) {
        const rdna4mtl4_family initFam =
            (want == RDNA4MTL4_FAM_COMPUTE && RDNA4MTL4_MAX_SEGMENTS < 2) ? RDNA4MTL4_FAM_GFX : want;
        VkResult result = [_allocator rdna4OpenSegment:&_recording family:initFam];
        if (result != VK_SUCCESS) {
            [_allocator rdna4Discard:&_recording];
            [NSException raise:NSInternalInconsistencyException format:@"Cannot open Metal 4 command segment (%d)", result];
        }
    } else {
        const rdna4mtl4_family cur = [self rdna4CurrentFamily];
        uint32_t nextNseg = 0;
        if (rdna4mtl4_segment_next(cur, want, _recording.segment_count, RDNA4MTL4_MAX_SEGMENTS, &nextNseg)) {
            const VkCommandBuffer prev = [self rdna4CurrentVk];
            [self rdna4FinishActiveSegment];
            VkResult endRes = vkEndCommandBuffer(prev);
            if (endRes != VK_SUCCESS) {
                [_allocator rdna4Discard:&_recording];
                [NSException raise:NSInternalInconsistencyException format:@"Cannot end Metal 4 command segment (%d)", endRes];
            }
            VkResult openRes = [_allocator rdna4OpenSegment:&_recording family:want];
            if (openRes != VK_SUCCESS) {
                [_allocator rdna4Discard:&_recording];
                [NSException raise:NSInternalInconsistencyException format:@"Cannot open Metal 4 command segment (%d)", openRes];
            }
        }
    }
    if (needRecording) {
        if (!_activeRecording) {
            _activeRecording = [[RDNA4CommandBuffer alloc] initWithMetal4Device:_device command:[self rdna4CurrentVk]];
            if (!_activeRecording) return NO;
            if (_logState && _logRingBuf)
                [_activeRecording rdna4AttachSharedLogState:_logState ringBuffer:_logRingBuf dictionaries:_logDicts];
            [_encoderRecordings addObject:_activeRecording];
        }
        for (RDNA4ResidencySet *set in _residency)
            [_activeRecording rdna4AttachResidencySnapshot:[set rdna4CommittedSnapshot]];
    }
    return YES;
}

- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator {
    [self rdna4BeginWithAllocator:allocator logState:nil];
}

- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator options:(MTL4CommandBufferOptions *)options {
    RDNA4LogState *ls = nil;
    if (options && options.logState) {
        id raw = options.logState;
        if (![raw isKindOfClass:[RDNA4LogState class]] || [(RDNA4LogState *)raw device] != _device)
            [NSException raise:NSInvalidArgumentException format:@"Metal 4 logState belongs to a different device"];
        ls = (RDNA4LogState *)raw;
    }
    [self rdna4BeginWithAllocator:allocator logState:ls];
}

- (void)rdna4BeginWithAllocator:(id<MTL4CommandAllocator>)allocator {
    [self rdna4BeginWithAllocator:allocator logState:nil];
}

- (void)rdna4BeginWithAllocator:(id<MTL4CommandAllocator>)allocator logState:(nullable RDNA4LogState *)logState {
    if (![allocator isKindOfClass:RDNA4MTL4CommandAllocator.class] || allocator.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Incompatible Metal 4 command allocator"];
    RDNA4LogState *prevLs = nil;
    RDNA4Buffer *prevRing = nil;
    @synchronized (self) {
        RDNA4MTL4CommandAllocator *owner = (RDNA4MTL4CommandAllocator *)allocator;
        if (_recording.state != RDNA4MTL4_IDLE && _allocator != owner)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 command buffer is still in use"];
        VkResult result = [owner rdna4BeginCommand:&_recording];
        if (result != VK_SUCCESS)
            [NSException raise:NSInternalInconsistencyException format:@"Cannot begin Metal 4 command buffer (%d)", result];
        prevLs = _logState;
        prevRing = _logRingBuf;
        _logState = nil;
        _logRingBuf = nil;
        _logDicts = nil;
        _allocator = owner;
        _renderChain = (rdna4mtl4_render_chain_entry){0};
        [_residency removeAllObjects];
        [_debugGroups removeAllObjects];
        _resources = [NSMutableArray array];
        _encoderRecordings = [NSMutableArray array];
        _activeRecording = nil;
        _encoder = nil;
        if (logState) {
            _logState = logState;
            _logRingBuf = [logState rdna4AcquireRingBuffer];
            if (_logRingBuf) _logDicts = [NSMutableArray array];
        }
    }
    if (prevLs && prevRing) [prevLs rdna4FinishRingBuffer:prevRing drain:NO dictionaries:nil];
}

- (void)endCommandBuffer {
    @synchronized (self) {
        if (_recording.state != RDNA4MTL4_RECORDING)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 command buffer is not recording"];
        if (_encoder)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 encoder must end before its command buffer"];
        if (!_recording.segment_count)
            [self rdna4EnsureSegmentForFamily:RDNA4MTL4_FAM_GFX withRecording:NO];
        [self rdna4FinishActiveSegment];
        const uint32_t segCount = _recording.segment_count;
        BOOL usedCompute = NO;
        for (uint32_t i = 0; i < segCount; ++i)
            if (_recording.segments[i].family == RDNA4MTL4_FAM_COMPUTE) usedCompute = YES;
        VkResult result = [_allocator rdna4EndCommand:&_recording];
        if (result != VK_SUCCESS)
            [NSException raise:NSInternalInconsistencyException format:@"Cannot end Metal 4 command buffer (%d)", result];
        _lastSegmentCount = segCount;
        _lastUsedCompute = usedCompute;
    }
}

- (uint32_t)rdna4PrepareSegments:(nonnull rdna4mtl4_segment *)outSegments
                        maxCount:(uint32_t)maxCount
                        retained:(nonnull NSMutableArray *)retained {
    @synchronized (self) {
        if (!_recording.segment_count || _recording.segment_count > maxCount || ![_allocator rdna4Submit:&_recording])
            return 0;
        memcpy(outSegments, _recording.segments, _recording.segment_count * sizeof(*outSegments));
        for (RDNA4ResidencySet *set in _residency) [retained addObject:[set rdna4CommittedSnapshot]];
        return _recording.segment_count;
    }
}

- (void)rdna4Unsubmit { @synchronized (self) { [_allocator rdna4Unsubmit:&_recording]; } }

// Move everything the GPU still needs into a second object. The app may begin this command buffer
// again as soon as commit returns, with a different allocator for each frame in flight.
- (nonnull RDNA4MTL4CommandBuffer *)rdna4DetachSubmission {
    RDNA4MTL4CommandBuffer *submission = [[RDNA4MTL4CommandBuffer alloc] initWithDevice:_device];
    submission.label = self.label;
    @synchronized (self) {
        rdna4mtl4_command_detach(&_recording, &submission->_recording);
        submission->_allocator = _allocator;
        submission->_renderChain = _renderChain;
        submission->_residency = _residency;
        submission->_resources = _resources;
        submission->_encoderRecordings = _encoderRecordings;
        submission->_lastSegmentCount = _lastSegmentCount;
        submission->_lastUsedCompute = _lastUsedCompute;
        submission->_logState = _logState;
        submission->_logRingBuf = _logRingBuf;
        submission->_logDicts = _logDicts;
        _allocator = nil;
        _renderChain = (rdna4mtl4_render_chain_entry){0};
        _residency = nil;
        _resources = nil;
        _encoderRecordings = nil;
        _activeRecording = nil;
        _logState = nil;
        _logRingBuf = nil;
        _logDicts = nil;
    }
    return submission;
}

- (void)rdna4CollectSurfaceIDs:(NSMutableSet<NSNumber *> *)surfaceIDs {
    @synchronized (self) {
        for (RDNA4CommandBuffer *rec in _encoderRecordings) [rec rdna4CollectMetal4SurfaceIDs:surfaceIDs];
    }
}

- (VkResult)rdna4CollectExtWaits:(nonnull rdna4mtl4_ext_wait_list *)outWaits {
    @synchronized (self) {
        for (RDNA4CommandBuffer *rec in _encoderRecordings) {
            VkSemaphore sems[GM_CB_MAX_EXT_WAITS];
            uint64_t vals[GM_CB_MAX_EXT_WAITS];
            VkPipelineStageFlags stages[GM_CB_MAX_EXT_WAITS];
            const uint32_t n = [rec rdna4CopyMetal4ExtWaits:sems vals:vals stages:stages maxCount:GM_CB_MAX_EXT_WAITS];
            for (uint32_t i = 0u; i < n; ++i) {
                if (!rdna4mtl4_ext_wait_add(outWaits, sems[i], vals[i], stages[i], false)) {
                    if (RDNA4R.ok && RDNA4R.coreDev.vk.wait_semaphores) {
                        VkSemaphoreWaitInfo wi = {
                            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                            .semaphoreCount = 1u,
                            .pSemaphores = &sems[i],
                            .pValues = &vals[i],
                        };
                        const uint64_t waitNs = rdna4_is_ws() ? UINT64_C(5000000000) : UINT64_C(30000000000);
                        VkResult wr = RDNA4R.coreDev.vk.wait_semaphores(RDNA4R.dev, &wi, waitNs);
                        if (wr == VK_ERROR_DEVICE_LOST) return wr;
                    }
                }
            }
        }
    }
    return VK_SUCCESS;
}

- (void)rdna4BeginAsyncResSyncCommit {
    @synchronized (self) {
        for (RDNA4CommandBuffer *rec in _encoderRecordings) {
            [rec rdna4BeginAsyncResSyncCommit];
        }
    }
}

- (void)rdna4AbortAsyncResSyncCommit {
    @synchronized (self) {
        for (RDNA4CommandBuffer *rec in _encoderRecordings) {
            [rec rdna4AbortAsyncResSyncCommit];
        }
    }
}

- (void)rdna4PublishSubmission:(uint64_t)epoch
                 syncobjHandle:(uint32_t)syncobjHandle
                    fenceValue:(uint64_t)fenceValue {
    @synchronized (self) {
        for (RDNA4CommandBuffer *rec in _encoderRecordings) {
            [rec rdna4PublishMetal4Submission:epoch syncobjHandle:syncobjHandle fenceValue:fenceValue];
        }
    }
}

- (NSArray<RDNA4FenceCheckpoint *> *)rdna4FenceUpdates {
    @synchronized (self) {
        if (!_encoderRecordings.count) return @[];
        if (_encoderRecordings.count == 1) return [_encoderRecordings[0] rdna4Metal4FenceUpdates];
        NSMutableArray<RDNA4FenceCheckpoint *> *all = [NSMutableArray array];
        for (RDNA4CommandBuffer *rec in _encoderRecordings)
            [all addObjectsFromArray:[rec rdna4Metal4FenceUpdates]];
        return all;
    }
}

- (NSArray<RDNA4FenceCheckpoint *> *)rdna4FenceWaits {
    @synchronized (self) {
        if (!_encoderRecordings.count) return @[];
        if (_encoderRecordings.count == 1) return [_encoderRecordings[0] rdna4Metal4FenceWaits];
        NSMutableArray<RDNA4FenceCheckpoint *> *waits = [NSMutableArray array];
        NSHashTable<RDNA4FenceCheckpoint *> *earlierUpdates = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
        for (RDNA4CommandBuffer *rec in _encoderRecordings) {
            for (RDNA4FenceCheckpoint *cp in [rec rdna4Metal4FenceWaits]) {
                if (![earlierUpdates containsObject:cp]) [waits addObject:cp];
            }
            for (RDNA4FenceCheckpoint *cp in [rec rdna4Metal4FenceUpdates])
                [earlierUpdates addObject:cp];
        }
        return waits;
    }
}

- (void)rdna4FailFences:(VkResult)fault {
    @synchronized (self) {
        for (RDNA4CommandBuffer *rec in _encoderRecordings) [rec rdna4FailMetal4FenceUpdates:fault];
    }
}

- (rdna4mtl4_render_chain_entry)rdna4RenderChain {
    @synchronized (self) { return _renderChain; }
}

- (void)rdna4Retire:(BOOL)submitted {
    RDNA4LogState *ls = nil;
    RDNA4Buffer *ring = nil;
    NSArray<RDNA4LogDictionary *> *dicts = nil;
    @synchronized (self) {
        if (submitted) {
            for (RDNA4CommandBuffer *rec in _encoderRecordings) [rec rdna4RetireMetal4Recording];
        }
        ls = _logState;
        ring = _logRingBuf;
        dicts = _logDicts;
        _logState = nil;
        _logRingBuf = nil;
        _logDicts = nil;
        [_allocator rdna4Retire:&_recording];
        _allocator = nil;
        [_residency removeAllObjects];
        _resources = nil;
        _encoderRecordings = nil;
        _activeRecording = nil;
    }
    if (ls && ring) [ls rdna4FinishRingBuffer:ring drain:submitted dictionaries:dicts];
}

- (void)useResidencySet:(id<MTLResidencySet>)residencySet {
    if (_recording.state != RDNA4MTL4_RECORDING || ![residencySet isKindOfClass:RDNA4ResidencySet.class] || residencySet.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 residency set requires an active recording on the same device"];
    if (!_residency) _residency = [NSMutableArray array];
    RDNA4ResidencySet *set = (RDNA4ResidencySet *)residencySet;
    [_residency addObject:set];
    [_activeRecording rdna4AttachResidencySnapshot:[set rdna4CommittedSnapshot]];
}

- (void)useResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])residencySets count:(NSUInteger)count {
    for (NSUInteger index = 0; index < count; ++index) [self useResidencySet:residencySets[index]];
}

- (void)pushDebugGroup:(NSString *)string {
    if (!_debugGroups) _debugGroups = [NSMutableArray array];
    [_debugGroups addObject:[string copy]];
}

- (void)popDebugGroup { [_debugGroups removeLastObject]; }

- (nullable RDNA4CommandBuffer *)rdna4SwitchActiveEncoderToGfx:(id<MTL4CommandEncoder>)encoder {
    @synchronized (self) {
        if (_recording.state != RDNA4MTL4_RECORDING || _encoder != encoder)
            return nil;
        if (![self rdna4EnsureSegmentForFamily:RDNA4MTL4_FAM_GFX withRecording:YES])
            return nil;
        return _activeRecording;
    }
}

- (void)rdna4EncoderEnded:(id<MTL4CommandEncoder>)encoder {
    if (_encoder == encoder) _encoder = nil;
}

- (nullable RDNA4CommandBuffer *)rdna4ActiveFXRecording {
    @synchronized (self) {
        if (_recording.state != RDNA4MTL4_RECORDING || _encoder)
            [NSException raise:NSInternalInconsistencyException
                        format:@"Metal 4 MetalFX encoding requires an active recording with no open encoder"];
        if (![self rdna4EnsureSegmentForFamily:RDNA4MTL4_FAM_GFX withRecording:YES]) return nil;
        return _activeRecording;
    }
}

API_AVAILABLE(macos(26.0))
static uint64_t rdna4_mtl4_render_pass_sig(MTL4RenderPassDescriptor *descriptor) {
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    #define RDNA4_FNV_MIX(val) do { h ^= (uint64_t)(val); h *= UINT64_C(0x100000001b3); } while (0)
    RDNA4_FNV_MIX(descriptor.defaultRasterSampleCount);
    RDNA4_FNV_MIX(descriptor.renderTargetWidth);
    RDNA4_FNV_MIX(descriptor.renderTargetHeight);
    RDNA4_FNV_MIX(descriptor.renderTargetArrayLength);
    for (NSUInteger i = 0; i < 8; ++i) {
        MTLRenderPassColorAttachmentDescriptor *att = descriptor.colorAttachments[i];
        id<MTLTexture> tex = att.texture;
        RDNA4_FNV_MIX((uintptr_t)(__bridge void *)tex);
        RDNA4_FNV_MIX(tex ? (uint64_t)tex.pixelFormat : 0u);
        RDNA4_FNV_MIX(att.level);
        RDNA4_FNV_MIX(att.slice);
        RDNA4_FNV_MIX(att.depthPlane);
    }
    MTLRenderPassDepthAttachmentDescriptor *depth = descriptor.depthAttachment;
    RDNA4_FNV_MIX((uintptr_t)(__bridge void *)depth.texture);
    RDNA4_FNV_MIX(depth.texture ? (uint64_t)depth.texture.pixelFormat : 0u);
    RDNA4_FNV_MIX(depth.level);
    RDNA4_FNV_MIX(depth.slice);
    MTLRenderPassStencilAttachmentDescriptor *stencil = descriptor.stencilAttachment;
    RDNA4_FNV_MIX((uintptr_t)(__bridge void *)stencil.texture);
    RDNA4_FNV_MIX(stencil.texture ? (uint64_t)stencil.texture.pixelFormat : 0u);
    RDNA4_FNV_MIX(stencil.level);
    RDNA4_FNV_MIX(stencil.slice);
    #undef RDNA4_FNV_MIX
    return h ? h : 1u;
}

- (nullable id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor {
    return [self renderCommandEncoderWithDescriptor:descriptor options:0];
}

- (nullable id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor
                                                           options:(MTL4RenderEncoderOptions)options {
    if (!descriptor || !rdna4mtl4_render_options_valid((uint64_t)options)) return nil;
    @synchronized (self) {
        if (_recording.state != RDNA4MTL4_RECORDING || _encoder)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 requires an active recording with no open encoder"];
        const uint64_t passSig = rdna4_mtl4_render_pass_sig(descriptor);
        rdna4mtl4_render_chain_entry nextChain = _renderChain;
        if (!rdna4mtl4_render_chain_record_encoder(&nextChain, true, (uint64_t)options, passSig))
            return nil;
        const rdna4mtl4_family want = rdna4mtl4_encoder_family(
            rdna4_is_ws() ? 1 : 0, [_allocator rdna4HasComputePool] ? 1 : 0, 1, 0, 0, 0, 0);
        if (![self rdna4EnsureSegmentForFamily:want withRecording:YES]) return nil;
        id<MTL4RenderCommandEncoder> encoder = rdna4_mtl4_render_encoder(self, _activeRecording, descriptor, options);
        if (!encoder) return nil;
        _renderChain = nextChain;
        _encoder = encoder;
        return encoder;
    }
}

- (nullable id<MTL4ComputeCommandEncoder>)computeCommandEncoder {
    @synchronized (self) {
        if (_recording.state != RDNA4MTL4_RECORDING || _encoder)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 requires an active recording with no open encoder"];
        rdna4mtl4_render_chain_entry nextChain = _renderChain;
        if (!rdna4mtl4_render_chain_record_encoder(&nextChain, false, 0u, 0u))
            [NSException raise:NSInternalInconsistencyException format:@"Cannot encode compute after a Suspending render pass in the same command buffer"];
        const rdna4mtl4_family want = rdna4mtl4_encoder_family(
            rdna4_is_ws() ? 1 : 0, [_allocator rdna4HasComputePool] ? 1 : 0, 0, 0,
            _residency.count != 0 ? 1 : 0, 0, 0);
        if (![self rdna4EnsureSegmentForFamily:want withRecording:YES]) return nil;
        id<MTL4ComputeCommandEncoder> encoder = rdna4_mtl4_compute_encoder(self, _activeRecording);
        if (!encoder) return nil;
        _renderChain = nextChain;
        _encoder = encoder;
        return encoder;
    }
}

- (nullable id<MTL4MachineLearningCommandEncoder>)machineLearningCommandEncoder {
#if __has_include(<Metal/MTL4MachineLearningPipeline.h>) && __has_include(<Metal/MTL4MachineLearningCommandEncoder.h>)
    @synchronized (self) {
        if (_recording.state != RDNA4MTL4_RECORDING || _encoder)
            [NSException raise:NSInternalInconsistencyException format:@"Metal 4 requires an active recording with no open encoder"];
        rdna4mtl4_render_chain_entry nextChain = _renderChain;
        if (!rdna4mtl4_render_chain_record_encoder(&nextChain, false, 0u, 0u))
            [NSException raise:NSInternalInconsistencyException format:@"Cannot encode machine learning after a Suspending render pass in the same command buffer"];
        if (![self rdna4EnsureSegmentForFamily:RDNA4MTL4_FAM_GFX withRecording:YES]) return nil;
        id<MTL4MachineLearningCommandEncoder> encoder = rdna4_mtl4_ml_encoder(self, _activeRecording);
        if (!encoder) return nil;
        _renderChain = nextChain;
        _encoder = encoder;
        return encoder;
    }
#else
    return nil;
#endif
}

- (RDNA4MTL4CounterHeap *)rdna4CounterHeap:(id<MTL4CounterHeap>)counterHeap {
    if (_recording.state != RDNA4MTL4_RECORDING || ![counterHeap isKindOfClass:RDNA4MTL4CounterHeap.class] ||
        [(RDNA4MTL4CounterHeap *)counterHeap buffer].device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 counters require an active recording and a heap on the same device"];
    return (RDNA4MTL4CounterHeap *)counterHeap;
}

- (void)writeTimestampIntoHeap:(id<MTL4CounterHeap>)counterHeap atIndex:(NSUInteger)index {
    @synchronized (self) {
        RDNA4MTL4CounterHeap *heap = [self rdna4CounterHeap:counterHeap];
        if (!_recording.segment_count ||
            (!_encoder && [self rdna4CurrentFamily] == RDNA4MTL4_FAM_COMPUTE && !RDNA4R.timestampComputeAndGraphics))
            [self rdna4EnsureSegmentForFamily:RDNA4MTL4_FAM_GFX withRecording:NO];
        [heap rdna4Write:[self rdna4CurrentVk] index:index];
        [_resources addObject:heap];
    }
}

- (void)resolveCounterHeap:(id<MTL4CounterHeap>)counterHeap withRange:(NSRange)range intoBuffer:(MTL4BufferRange)bufferRange
                 waitFence:(nullable id<MTLFence>)fenceToWait updateFence:(nullable id<MTLFence>)fenceToUpdate {
    @synchronized (self) {
        RDNA4MTL4CounterHeap *heap = [self rdna4CounterHeap:counterHeap];
        [heap rdna4ValidateRange:range];
        if (!range.length) return;
        const BOOL needFences = fenceToWait != nil || fenceToUpdate != nil;
        if (!_recording.segment_count) {
            if (![self rdna4EnsureSegmentForFamily:RDNA4MTL4_FAM_GFX withRecording:needFences])
                [NSException raise:NSInternalInconsistencyException format:@"Cannot initialize the Metal 4 recording"];
        } else if (needFences && ![self rdna4EnsureSegmentForFamily:[self rdna4CurrentFamily] withRecording:YES]) {
            [NSException raise:NSInternalInconsistencyException format:@"Cannot initialize the Metal 4 recording"];
        }
        const VkDeviceSize bytes = range.length * sizeof(MTL4TimestampHeapEntry);
        VkDeviceSize offset;
        RDNA4Buffer *destination = rdna4_mtl4_lookup_buffer(_device, bufferRange.bufferAddress, bufferRange.length, &offset);
        if (!destination || [destination rdna4HostReadOnly] || bytes > bufferRange.length ||
            (([destination rdna4VkOffset] + offset) % sizeof(MTL4TimestampHeapEntry)))
            [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 counter resolve buffer range"];
        RDNA4Buffer *source = heap.buffer;
        const VkBufferCopy region = {.srcOffset = [source rdna4VkOffset] + range.location * sizeof(MTL4TimestampHeapEntry),
            .dstOffset = [destination rdna4VkOffset] + offset, .size = bytes};
        const VkCommandBuffer cmd = [self rdna4CurrentVk];
        if (fenceToWait) [_activeRecording rdna4WaitForFence:fenceToWait];
        else rdna4_full_barrier(cmd);
        vkCmdCopyBuffer(cmd, [source vkBuffer], [destination vkBuffer], 1, &region);
        if (fenceToUpdate) [_activeRecording rdna4UpdateFence:fenceToUpdate];
        [_resources addObject:heap];
        [_resources addObject:destination];
    }
}
@end

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4CommitFeedback : NSObject <MTL4CommitFeedback>
@property (readonly, nonatomic, nullable) NSError *error;
@property (readonly, nonatomic) CFTimeInterval GPUStartTime, GPUEndTime;
- (instancetype)initWithResult:(VkResult)result start:(CFTimeInterval)start end:(CFTimeInterval)end;
@end

@implementation RDNA4MTL4CommitFeedback
- (instancetype)initWithResult:(VkResult)result start:(CFTimeInterval)start end:(CFTimeInterval)end {
    if (!(self = [super init])) return nil;
    _GPUStartTime = start;
    _GPUEndTime = end;
    if (result != VK_SUCCESS) {
        MTLCommandBufferError code = MTLCommandBufferErrorInternal;
        if (result == VK_TIMEOUT) code = MTLCommandBufferErrorTimeout;
        if (result == VK_ERROR_DEVICE_LOST) code = MTLCommandBufferErrorDeviceRemoved;
        _error = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:code
            userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"Metal 4 queue failed (%d)", result]}];
    }
    return self;
}
@end

static void rdna4_mtl4_resolve_timing(rdna4mtl4_timing timing, uint64_t earliest, uint64_t retiredHost, double *times) {
    uint64_t ticks[2];
    if (vkGetQueryPoolResults(RDNA4R.dev, timing.queries, 0, 2, sizeof(ticks), ticks, sizeof(*ticks),
            VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
    double nanoseconds[2];
    BOOL resolved = NO;
    if (RDNA4R.calibratedTimestamps) {
        const VkCalibratedTimestampInfoKHR domain = {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,
            .timeDomain = VK_TIME_DOMAIN_DEVICE_KHR};
        uint64_t calibration = 0, deviation = 0;
        const uint64_t before = rdna4_now();
        const VkResult result = RDNA4R.calibratedTimestamps(RDNA4R.dev, 1, &domain, &calibration, &deviation);
        const uint64_t after = rdna4_now();
        if (result == VK_SUCCESS && calibration && after - before <= 2000000 && deviation <= 2000000 &&
            rdna4mtl4_feedback_times(ticks, calibration, RDNA4R.timestampValidBits, RDNA4R.timestampPeriod,
                before + (after - before) * 0.5, nanoseconds) &&
            nanoseconds[0] + 2000000 >= earliest && nanoseconds[1] <= retiredHost + 2000000)
            resolved = YES;
    }
    if (!resolved) {
        resolved = rdna4mtl4_feedback_window_times(ticks, RDNA4R.timestampValidBits,
            RDNA4R.timestampPeriod, earliest, retiredHost, nanoseconds);
    }
    if (!resolved) return;
    times[0] = nanoseconds[0] / (double)NSEC_PER_SEC;
    times[1] = nanoseconds[1] / (double)NSEC_PER_SEC;
}

API_AVAILABLE(macos(26.0))
@protocol RDNA4MTL4FeedbackDispatch <NSObject>
- (void)executeBlocksWithCommitFeedback:(id<MTL4CommitFeedback>)feedback;
@end

API_AVAILABLE(macos(26.0))
@interface MTL4CommitOptions (GarnetMetal4Feedback)
- (nullable id<RDNA4MTL4FeedbackDispatch>)commitFeedbackDispatch;
@end

typedef struct {
    uint32_t offset, count;
    rdna4mtl4_family family;
} RDNA4MTL4SubmitRun;

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4CommandQueue : NSObject <MTL4CommandQueue>
@property (readonly, nonnull) id<MTLDevice> device;
@property (readonly, nullable) NSString *label;
- (nullable instancetype)initWithDevice:(nonnull id<MTLDevice>)device descriptor:(nullable MTL4CommandQueueDescriptor *)descriptor;
- (NSArray *)rdna4ResidencySnapshots;
- (NSString *)rdna4LastSubmittedQueue;
@end

static pthread_mutex_t rdna4_mtl4_queues_lock = PTHREAD_MUTEX_INITIALIZER;
static NSHashTable * _Nullable rdna4_mtl4_queues;

GARNET_INTERNAL NSArray *rdna4_mtl4_queue_residency_snapshots(id device) {
    if (!device) return @[];
    if (@available(macOS 26.0, *)) {
        NSMutableArray<RDNA4MTL4CommandQueue *> *queues = [NSMutableArray array];
        pthread_mutex_lock(&rdna4_mtl4_queues_lock);
        for (RDNA4MTL4CommandQueue *queue in rdna4_mtl4_queues) {
            if (queue.device == device) [queues addObject:queue];
        }
        pthread_mutex_unlock(&rdna4_mtl4_queues_lock);
        if (!queues.count) return @[];
        NSMutableArray *snapshots = [NSMutableArray array];
        for (RDNA4MTL4CommandQueue *queue in queues)
            [snapshots addObjectsFromArray:[queue rdna4ResidencySnapshots]];
        return snapshots;
    }
    return @[];
}

static VkResult rdna4_mtl4_wait_external_fences(NSArray<RDNA4FenceCheckpoint *> *waits, _Atomic int *queueFault) {
    if (!waits.count) return VK_SUCCESS;
    const uint64_t deadline = rdna4_now() + UINT64_C(60000000000);
    useconds_t delayUs = 100;
    for (;;) {
        VkResult fault = (VkResult)atomic_load(queueFault);
        if (fault != VK_SUCCESS) return fault;
        BOOL pending = NO;
        for (RDNA4FenceCheckpoint *checkpoint in waits) {
            int state = atomic_load_explicit(&checkpoint->state, memory_order_acquire);
            if (state == RDNA4FenceCheckpointReady) continue;
            if (state == RDNA4FenceCheckpointFailed) {
                int reason = atomic_load_explicit(&checkpoint->fault, memory_order_relaxed);
                return reason ? (VkResult)reason : VK_ERROR_UNKNOWN;
            }
            pending = YES;
        }
        if (!pending) return VK_SUCCESS;
        if (rdna4_now() >= deadline) return VK_TIMEOUT;
        usleep(delayUs);
        if (delayUs < 1000) delayUs *= 2;
    }
}

@protocol RDNA4MTL4TexturedDrawable <MTLDrawable>
@optional
@property (readonly, nonatomic, nullable) id<MTLTexture> texture;
- (void)waitOnCommandQueue:(id)queue;
- (void)signalOnCommandQueue:(id)queue;
@end

static pthread_mutex_t rdna4_mtl4_surfaces_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t rdna4_mtl4_surfaces_cond = PTHREAD_COND_INITIALIZER;
static rdna4mtl4_surface_tracker rdna4_mtl4_surfaces;
static const void *const rdna4_mtl4_work_key = &rdna4_mtl4_work_key;
static const void *const rdna4_mtl4_retire_key = &rdna4_mtl4_retire_key;

static uint32_t rdna4_mtl4_validate_drawable(id<MTLDrawable> _Nullable drawable, id<MTLDevice> device) {
    if (!drawable)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 drawable must not be nil"];
    if (![drawable respondsToSelector:@selector(texture)]) return 0;
    id<MTLTexture> texture = [(id<RDNA4MTL4TexturedDrawable>)drawable texture];
    if (texture && texture.device != device)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 drawable belongs to a different device"];
    if (texture && [texture isKindOfClass:RDNA4Texture.class]) {
        IOSurfaceRef surface = [(RDNA4Texture *)texture rdna4UCSurface];
        if (surface) return (uint32_t)IOSurfaceGetID(surface);
    }
    return 0;
}

static VkResult rdna4_mtl4_wait_surface(uint32_t surfaceID, uint64_t targetSeq, _Atomic int *queueFault) {
    if (!surfaceID || !targetSeq) return VK_SUCCESS;
    const uint64_t deadline = rdna4_now() + UINT64_C(60000000000);
    pthread_mutex_lock(&rdna4_mtl4_surfaces_lock);
    VkResult result = VK_SUCCESS;
    for (;;) {
        result = (VkResult)atomic_load(queueFault);
        if (result != VK_SUCCESS) break;
        if (rdna4mtl4_surface_is_done(&rdna4_mtl4_surfaces, surfaceID, targetSeq)) break;
        const uint64_t now = rdna4_now();
        if (now >= deadline) { result = VK_TIMEOUT; break; }
        uint64_t remain = deadline - now;
        if (remain > UINT64_C(50000000)) remain = UINT64_C(50000000);
        struct timespec rel = { .tv_sec = (time_t)(remain / UINT64_C(1000000000)),
                                .tv_nsec = (long)(remain % UINT64_C(1000000000)) };
        (void)pthread_cond_timedwait_relative_np(&rdna4_mtl4_surfaces_cond, &rdna4_mtl4_surfaces_lock, &rel);
    }
    pthread_mutex_unlock(&rdna4_mtl4_surfaces_lock);
    return result;
}

// QuartzCore's CAMetalDrawable exposes signalOnCommandQueue: (which invokes
// [queue signalEvent:sharedEvent value:1]), but [drawable present] does not wait
// on CPU-signaled shared events alone; arm QuartzCore's event bookkeeping here and
// still drain retirement synchronously in signalDrawable: to guarantee zero tearing.
static void rdna4_mtl4_arm_drawable_signal(id<MTLDrawable> drawable, id queue) {
    if ([drawable respondsToSelector:@selector(signalOnCommandQueue:)])
        [(id<RDNA4MTL4TexturedDrawable>)drawable signalOnCommandQueue:queue];
}

/* One-shot command buffer for the Managed upload that precedes a commit. */
static VkResult rdna4_mtl4_open_upload(BOOL compute, VkCommandPool *pool, VkCommandBuffer *command) {
    const VkCommandPoolCreateInfo poolInfo = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
        .queueFamilyIndex = compute ? RDNA4R.computeQfi : RDNA4R.qfi};
    VkResult result = vkCreateCommandPool(RDNA4R.dev, &poolInfo, NULL, pool);
    if (result != VK_SUCCESS) return result;
    const VkCommandBufferAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = *pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1u};
    result = vkAllocateCommandBuffers(RDNA4R.dev, &allocation, command);
    if (result != VK_SUCCESS) return result;
    const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    return vkBeginCommandBuffer(*command, &begin);
}

@implementation RDNA4MTL4CommandQueue {
    dispatch_queue_t _work, _retirement, _feedbackQueue;
    _Atomic int _fault;          // Sticky: the queue is finished.
    VkResult _nextCommitFault;   // _work only: reported by the next commit, then cleared.
    NSMutableSet<RDNA4ResidencySet *> *_residency;
    VkSemaphore _orderSem;
    uint32_t _orderTlKhandle;
    garnet_async_qorder_t _order;
    _Atomic uint32_t _lastSubmittedCompute;
}

- (nullable instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(nullable MTL4CommandQueueDescriptor *)descriptor {
    if (!(self = [super init])) return nil;
    _device = device;
    _label = [descriptor.label copy];
    _work = dispatch_queue_create("garnet.metal4.queue", DISPATCH_QUEUE_SERIAL);
    _retirement = dispatch_queue_create("garnet.metal4.retirement", DISPATCH_QUEUE_SERIAL);
    _feedbackQueue = descriptor.feedbackQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    dispatch_queue_set_specific(_work, rdna4_mtl4_work_key, (__bridge void *)self, NULL);
    dispatch_queue_set_specific(_retirement, rdna4_mtl4_retire_key, (__bridge void *)self, NULL);
    _residency = [NSMutableSet set];
    _order = (garnet_async_qorder_t){0, 0};
    atomic_init(&_lastSubmittedCompute, 0u);
    const BOOL needAsyncOrder = (!rdna4_is_ws() && RDNA4R.asyncComputeOn &&
                                 RDNA4R.computeQ != VK_NULL_HANDLE &&
                                 RDNA4R.computeQfi != RDNA4R.qfi);
    const BOOL wantTimeline = (needAsyncOrder || RDNA4R.coreDev.feats.timeline_semaphore);
    if (RDNA4R.ok && wantTimeline && vkCreateSemaphore && vkDestroySemaphore) {
        const VkSemaphoreTypeCreateInfo stci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
            .initialValue = 0,
        };
        const VkSemaphoreCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = &stci,
        };
        if (vkCreateSemaphore(RDNA4R.dev, &sci, NULL, &_orderSem) != VK_SUCCESS) {
            _orderSem = VK_NULL_HANDLE;
            if (needAsyncOrder) return nil;
        } else if (RDNA4R.coreDev.vk.radv_export_timeline_syncobj_v1) {
            uint32_t kh = 0u;
            if (RDNA4R.coreDev.vk.radv_export_timeline_syncobj_v1(RDNA4R.dev, _orderSem, &kh) == 0 &&
                kh != 0u) {
                _orderTlKhandle = kh;
            }
        }
    }
    pthread_mutex_lock(&rdna4_mtl4_queues_lock);
    if (!rdna4_mtl4_queues) rdna4_mtl4_queues = [NSHashTable weakObjectsHashTable];
    [rdna4_mtl4_queues addObject:self];
    pthread_mutex_unlock(&rdna4_mtl4_queues_lock);
    return self;
}

- (void)dealloc {
    pthread_mutex_lock(&rdna4_mtl4_queues_lock);
    [rdna4_mtl4_queues removeObject:self];
    pthread_mutex_unlock(&rdna4_mtl4_queues_lock);
    if (RDNA4R.ok && _orderSem && vkDestroySemaphore) vkDestroySemaphore(RDNA4R.dev, _orderSem, NULL);
}

- (NSString *)rdna4LastSubmittedQueue {
    return atomic_load_explicit(&_lastSubmittedCompute, memory_order_acquire) ? @"mec" : @"gfx";
}

- (NSArray *)rdna4ResidencySnapshots {
    @synchronized (self) {
        if (!_residency.count) return @[];
        NSMutableArray *snapshots = [NSMutableArray arrayWithCapacity:_residency.count];
        for (RDNA4ResidencySet *set in _residency) {
            id snap = [set rdna4CommittedSnapshot];
            if (snap) [snapshots addObject:snap];
        }
        return snapshots;
    }
}

- (void)commit:(const id<MTL4CommandBuffer> _Nonnull[_Nonnull])buffers count:(NSUInteger)count {
    [self rdna4Commit:buffers count:count feedbackDispatch:nil];
}

- (void)commit:(const id<MTL4CommandBuffer> _Nonnull[_Nonnull])buffers count:(NSUInteger)count
       options:(MTL4CommitOptions *)options {
    if (options && ![options respondsToSelector:@selector(commitFeedbackDispatch)])
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 commit feedback is unavailable on this runtime"];
    id<RDNA4MTL4FeedbackDispatch> feedbackDispatch = [options commitFeedbackDispatch];
    if (feedbackDispatch && ![feedbackDispatch respondsToSelector:@selector(executeBlocksWithCommitFeedback:)])
        [NSException raise:NSInvalidArgumentException format:@"Incompatible Metal 4 commit feedback dispatcher"];
    [self rdna4Commit:buffers count:count feedbackDispatch:feedbackDispatch];
}

- (void)rdna4Commit:(const id<MTL4CommandBuffer> _Nonnull[_Nonnull])buffers count:(NSUInteger)count
   feedbackDispatch:(nullable id<RDNA4MTL4FeedbackDispatch>)feedbackDispatch {
    if (!count) return;
    if (!buffers || count > (UINT32_MAX - 2u) / (RDNA4MTL4_MAX_SEGMENTS * 2u) ||
        count > SIZE_MAX / (RDNA4MTL4_MAX_SEGMENTS * 2u * sizeof(VkCommandBuffer)) ||
        count > SIZE_MAX / (RDNA4MTL4_MAX_SEGMENTS * sizeof(rdna4mtl4_segment)))
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 command buffer array"];
    NSMutableArray<RDNA4MTL4CommandBuffer *> *batch = [NSMutableArray arrayWithCapacity:count];
    NSMutableArray *retained = [NSMutableArray array];
    NSMutableData *segStorage = [NSMutableData dataWithLength:count * RDNA4MTL4_MAX_SEGMENTS * sizeof(rdna4mtl4_segment)];
    rdna4mtl4_segment *segments = segStorage.mutableBytes;
    uint32_t totalSegments = 0;
    NSMutableArray<RDNA4FenceCheckpoint *> *externalWaits = [NSMutableArray array];
    @synchronized (self) {
        for (NSUInteger index = 0; index < count; ++index) {
            id<MTL4CommandBuffer> buffer = buffers[index];
            uint32_t segCount = 0;
            if ([buffer isKindOfClass:RDNA4MTL4CommandBuffer.class] && buffer.device == _device) {
                segCount = [(RDNA4MTL4CommandBuffer *)buffer rdna4PrepareSegments:segments + totalSegments
                                                                         maxCount:RDNA4MTL4_MAX_SEGMENTS
                                                                         retained:retained];
            }
            if (!segCount) {
                for (RDNA4MTL4CommandBuffer *prepared in batch) [prepared rdna4Unsubmit];
                [NSException raise:NSInvalidArgumentException format:@"Metal 4 commit requires distinct ended command buffers on the same device"];
            }
            totalSegments += segCount;
            [batch addObject:(RDNA4MTL4CommandBuffer *)buffer];
        }
        {
            NSMutableData *chainData = [NSMutableData dataWithLength:count * sizeof(rdna4mtl4_render_chain_entry)];
            rdna4mtl4_render_chain_entry *chains = chainData.mutableBytes;
            for (NSUInteger index = 0; index < count; ++index)
                chains[index] = [batch[index] rdna4RenderChain];
            if (!rdna4mtl4_render_chain_validate_batch(chains, count)) {
                for (RDNA4MTL4CommandBuffer *prepared in batch) [prepared rdna4Unsubmit];
                [NSException raise:NSInvalidArgumentException
                            format:@"Metal 4 commit has an unbalanced or mismatched Suspending/Resuming render pass chain"];
            }
        }
        size_t totalWaits = 0, totalUpdates = 0;
        NSMutableArray<NSArray<RDNA4FenceCheckpoint *> *> *waitLists = [NSMutableArray arrayWithCapacity:count];
        NSMutableArray<NSArray<RDNA4FenceCheckpoint *> *> *updateLists = [NSMutableArray arrayWithCapacity:count];
        for (RDNA4MTL4CommandBuffer *buffer in batch) {
            NSArray<RDNA4FenceCheckpoint *> *w = [buffer rdna4FenceWaits];
            NSArray<RDNA4FenceCheckpoint *> *u = [buffer rdna4FenceUpdates];
            [waitLists addObject:w];
            [updateLists addObject:u];
            totalWaits += w.count;
            totalUpdates += u.count;
        }
        if (totalWaits) {
            NSMutableData *itemData = [NSMutableData dataWithLength:count * sizeof(rdna4mtl4_fence_batch_item)];
            NSMutableData *waitData = [NSMutableData dataWithLength:totalWaits * sizeof(uint64_t)];
            NSMutableData *updateData = [NSMutableData dataWithLength:(totalUpdates ?: 1) * sizeof(uint64_t)];
            NSMutableData *extData = [NSMutableData dataWithLength:totalWaits * sizeof(uint64_t)];
            rdna4mtl4_fence_batch_item *items = itemData.mutableBytes;
            uint64_t *waitTokens = waitData.mutableBytes;
            uint64_t *updateTokens = updateData.mutableBytes;
            uint64_t *extTokens = extData.mutableBytes;
            NSMutableDictionary<NSNumber *, RDNA4FenceCheckpoint *> *waitMap = [NSMutableDictionary dictionaryWithCapacity:totalWaits];
            size_t waitCursor = 0, updateCursor = 0;
            for (NSUInteger index = 0; index < count; ++index) {
                NSArray<RDNA4FenceCheckpoint *> *w = waitLists[index];
                NSArray<RDNA4FenceCheckpoint *> *u = updateLists[index];
                items[index] = (rdna4mtl4_fence_batch_item){waitCursor, w.count, updateCursor, u.count};
                for (RDNA4FenceCheckpoint *cp in w) {
                    uint64_t token = (uint64_t)(uintptr_t)(__bridge void *)cp;
                    waitTokens[waitCursor++] = token;
                    waitMap[@(token)] = cp;
                }
                for (RDNA4FenceCheckpoint *cp in u)
                    updateTokens[updateCursor++] = (uint64_t)(uintptr_t)(__bridge void *)cp;
            }
            size_t extCount = 0;
            if (!rdna4mtl4_fence_batch_plan(items, count, waitTokens, updateTokens, extTokens, totalWaits, &extCount)) {
                for (RDNA4MTL4CommandBuffer *prepared in batch) [prepared rdna4Unsubmit];
                [NSException raise:NSInvalidArgumentException format:@"Metal 4 commit has a reverse-order or cyclic fence dependency"];
            }
            for (size_t index = 0; index < extCount; ++index) {
                RDNA4FenceCheckpoint *cp = waitMap[@(extTokens[index])];
                if (cp) [externalWaits addObject:cp];
            }
        }
        // The batch is accepted: from here on it works on the submissions, not on the app's objects.
        for (NSUInteger index = 0; index < count; ++index)
            batch[index] = [batch[index] rdna4DetachSubmission];
        for (RDNA4ResidencySet *set in _residency) [retained addObject:[set rdna4CommittedSnapshot]];
        NSMutableSet<NSNumber *> *touchedSurfaces = [NSMutableSet set];
        for (RDNA4MTL4CommandBuffer *buffer in batch) [buffer rdna4CollectSurfaceIDs:touchedSurfaces];
        uint64_t surfaceSeq = 0;
        bool surfaceOverflowed = false;
        if (touchedSurfaces.count) {
            NSMutableData *sidData = [NSMutableData dataWithLength:touchedSurfaces.count * sizeof(uint32_t)];
            uint32_t *sids = sidData.mutableBytes;
            size_t sidCount = 0;
            for (NSNumber *sid in touchedSurfaces) sids[sidCount++] = sid.unsignedIntValue;
            pthread_mutex_lock(&rdna4_mtl4_surfaces_lock);
            surfaceSeq = rdna4mtl4_surface_begin(&rdna4_mtl4_surfaces, sids, sidCount, &surfaceOverflowed);
            pthread_mutex_unlock(&rdna4_mtl4_surfaces_lock);
        }
        if (RDNA4R.coreDev.bar.full_bar || RDNA4R.coreDev.bar.shared_vram_mode != GM_SHARED_VRAM_FORCE_OFF) gm_wc_sfence();
        for (RDNA4MTL4CommandBuffer *buffer in batch) [buffer rdna4BeginAsyncResSyncCommit];
        dispatch_async(_work, ^{
            VkFence fence = VK_NULL_HANDLE;
            VkResult result = (VkResult)atomic_load(&self->_fault);
            BOOL stopsQueue = NO;
            if (result == VK_SUCCESS) {
                result = self->_nextCommitFault;
                self->_nextCommitFault = VK_SUCCESS;
            }
            BOOL submitted = NO;
            uint64_t submissionEpoch = 0;
            uint64_t earliest = 0;
            rdna4mtl4_timing timing = {0};
            if (result == VK_SUCCESS && externalWaits.count)
                result = rdna4_mtl4_wait_external_fences(externalWaits, &self->_fault);
            if (result == VK_SUCCESS) result = rdna4_fence_take(&fence);

            const rdna4mtl4_segment *flatSegs = segStorage.bytes;
            BOOL allCompute = YES, anyCompute = NO;
            for (uint32_t i = 0; i < totalSegments; ++i) {
                if (flatSegs[i].family == RDNA4MTL4_FAM_COMPUTE) anyCompute = YES;
                else allCompute = NO;
            }
            rdna4mtl4_family timingFamily = RDNA4MTL4_FAM_GFX;
            if (result == VK_SUCCESS && feedbackDispatch && RDNA4R.timestampValidBits &&
                totalSegments <= UINT32_MAX - 2u) {
                PFN_vkCmdWriteTimestamp2 writeTimestamp = (PFN_vkCmdWriteTimestamp2)vkGetDeviceProcAddr(RDNA4R.dev, "vkCmdWriteTimestamp2");
                if (writeTimestamp && vkGetQueryPoolResults) {
                    const BOOL computeTiming = allCompute && RDNA4R.asyncComputeOn &&
                        RDNA4R.computeQ != VK_NULL_HANDLE && RDNA4R.timestampComputeAndGraphics;
                    const uint32_t timingQfi = computeTiming ? RDNA4R.computeQfi : RDNA4R.qfi;
                    if (rdna4mtl4_timing_open(RDNA4R.dev, timingQfi, writeTimestamp, &timing))
                        timingFamily = computeTiming ? RDNA4MTL4_FAM_COMPUTE : RDNA4MTL4_FAM_GFX;
                }
            }

            // Build coalesced per-family submission runs, bracketing with timing markers when active.
            const uint32_t maxCmds = totalSegments * 2u + 2u;
            // Slot 0 stays free for a Managed upload ahead of the first run.
            NSMutableData *cmdData = [NSMutableData dataWithLength:(maxCmds + 1u) * sizeof(VkCommandBuffer)];
            NSMutableData *runData = [NSMutableData dataWithLength:maxCmds * sizeof(RDNA4MTL4SubmitRun)];
            VkCommandBuffer *runCmds = cmdData.mutableBytes;
            RDNA4MTL4SubmitRun *runs = runData.mutableBytes;
            uint32_t cmdCount = 1u, runCount = 0;
            if (timing.queries) {
                runs[runCount++] = (RDNA4MTL4SubmitRun){cmdCount, 1u, timingFamily};
                runCmds[cmdCount++] = timing.commands[0];
            }
            for (uint32_t i = 0; i < totalSegments; ++i) {
                const uint32_t add = flatSegs[i].linear_init ? 2u : 1u;
                if (runCount && runs[runCount - 1].family == flatSegs[i].family) {
                    runs[runCount - 1].count += add;
                } else {
                    runs[runCount++] = (RDNA4MTL4SubmitRun){cmdCount, add, flatSegs[i].family};
                }
                if (flatSegs[i].linear_init) runCmds[cmdCount++] = flatSegs[i].linear_init;
                runCmds[cmdCount++] = flatSegs[i].command;
            }
            if (timing.queries) {
                if (runCount && runs[runCount - 1].family == timingFamily) {
                    runs[runCount - 1].count++;
                } else {
                    runs[runCount++] = (RDNA4MTL4SubmitRun){cmdCount, 1u, timingFamily};
                }
                runCmds[cmdCount++] = timing.commands[1];
            }

            rdna4mtl4_ext_wait_list extWaits;
            memset(&extWaits, 0, sizeof(extWaits));
            if (result == VK_SUCCESS) {
                for (RDNA4MTL4CommandBuffer *buffer in batch) {
                    result = [buffer rdna4CollectExtWaits:&extWaits];
                    if (result != VK_SUCCESS) break;
                }
            }
            uint64_t lastSignalVal = 0ull;
            /* GPU addresses in argument tables do not say which buffers are read, so upload every
             * dirty Managed buffer ahead of the batch. */
            VkCommandPool uploadPool = VK_NULL_HANDLE;
            VkCommandBuffer uploadCmd = VK_NULL_HANDLE;
            uint64_t uploadSerial = 0ull;
            if (result == VK_SUCCESS && runCount) {
                if (rdna4_managed_any_dirty_count() != 0u) {
                    const BOOL computeFirst = runs[0].family == RDNA4MTL4_FAM_COMPUTE &&
                        RDNA4R.asyncComputeOn && RDNA4R.computeQ != VK_NULL_HANDLE;
                    result = rdna4_mtl4_open_upload(computeFirst, &uploadPool, &uploadCmd);
                } else if (atomic_load_explicit(&RDNA4R.managedMgr.prep_active, memory_order_acquire) > 0u) {
                    // Another queue has drained the ranges but not yet published its upload.
                    pthread_mutex_lock(&RDNA4R.managedMgr.submit_mu);
                    pthread_mutex_unlock(&RDNA4R.managedMgr.submit_mu);
                }
            }
            if (result == VK_SUCCESS) {
                for (uint32_t r = 0; r < runCount && result == VK_SUCCESS; ++r) {
                    const BOOL isComp = runs[r].family == RDNA4MTL4_FAM_COMPUTE &&
                        RDNA4R.asyncComputeOn && RDNA4R.computeQ != VK_NULL_HANDLE;
                    VkSemaphore azSem = VK_NULL_HANDLE;
                    uint64_t azVal = 0ull;
                    if (isComp) {
                        BOOL needCpuDrain = NO;
                        if (!rdna4_mem_zero_get_gpu_wait(&azSem, &azVal, NULL, &needCpuDrain) && needCpuDrain) {
                            rdna4_mem_zero_drain();
                        }
                    }
                    const VkFence runFence = (r + 1u == runCount) ? fence : VK_NULL_HANDLE;
                    VkTimelineSemaphoreSubmitInfo tsi = {
                        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                    };
                    rdna4mtl4_ext_wait_list runWaits;
                    memset(&runWaits, 0, sizeof(runWaits));
                    VkSubmitInfo si = {
                        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = runs[r].count,
                        .pCommandBuffers = runCmds + runs[r].offset,
                    };
                    const garnet_async_qorder_t orderBefore = self->_order;
                    garnet_async_submit_order_t ord = {0u, 0u};
                    VkSemaphore sigSems[2];
                    uint64_t sigVals[2];
                    uint32_t sigCount = 0u;
                    if (self->_orderSem != VK_NULL_HANDLE) {
                        ord = garnet_async_qorder_next(&self->_order, isComp ? 1 : 0);
                        sigSems[sigCount] = self->_orderSem;
                        sigVals[sigCount++] = ord.signal_value;
                        if (ord.wait_value > 0u) {
                            (void)rdna4mtl4_ext_wait_add(&runWaits, self->_orderSem, ord.wait_value,
                                isComp ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
                                       : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                isComp ? true : false);
                        }
                    }
                    if (isComp && azSem != VK_NULL_HANDLE && azVal != 0ull) {
                        (void)rdna4mtl4_ext_wait_add(&runWaits, azSem, azVal,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                            VK_PIPELINE_STAGE_TRANSFER_BIT |
                            VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                            true);
                    }
                    VkSemaphore mgdSem = VK_NULL_HANDLE;
                    uint64_t mgdVal = 0ull;
                    if (gm_managed_prior_upload_wait(&RDNA4R.coreDev, &RDNA4R.managedMgr,
                                                     isComp ? true : false, &mgdSem, &mgdVal)) {
                        (void)rdna4mtl4_ext_wait_add(&runWaits, mgdSem, mgdVal,
                            isComp ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                                      VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT)
                                   : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            isComp ? true : false);
                    }
                    if ((r == 0u || self->_orderSem == VK_NULL_HANDLE) && extWaits.count > 0u) {
                        for (uint32_t ew = 0u; ew < extWaits.count; ++ew) {
                            if (!rdna4mtl4_ext_wait_add(&runWaits, extWaits.sems[ew],
                                                        extWaits.vals[ew], extWaits.stages[ew],
                                                        isComp ? true : false)) {
                                if (RDNA4R.coreDev.vk.wait_semaphores) {
                                    VkSemaphoreWaitInfo wi = {
                                        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                                        .semaphoreCount = 1u,
                                        .pSemaphores = &extWaits.sems[ew],
                                        .pValues = &extWaits.vals[ew],
                                    };
                                    const uint64_t waitNs = rdna4_is_ws() ? UINT64_C(5000000000) : UINT64_C(30000000000);
                                    VkResult wr = RDNA4R.coreDev.vk.wait_semaphores(RDNA4R.dev, &wi, waitNs);
                                    if (wr == VK_ERROR_DEVICE_LOST) { result = wr; break; }
                                }
                            }
                        }
                        if (result != VK_SUCCESS) break;
                    }
                    if (runWaits.count > 0u) {
                        tsi.waitSemaphoreValueCount = runWaits.count;
                        tsi.pWaitSemaphoreValues = runWaits.vals;
                        si.waitSemaphoreCount = runWaits.count;
                        si.pWaitSemaphores = runWaits.sems;
                        si.pWaitDstStageMask = runWaits.stages;
                    }
                    gm_managed_external_upload_t upload;
                    BOOL uploading = NO;
                    if (r == 0u && uploadCmd != VK_NULL_HANDLE) {
                        const uint32_t ranges = gm_managed_external_upload_begin(&upload, &RDNA4R.coreDev,
                            &RDNA4R.managedMgr, &RDNA4P.core, uploadCmd, isComp ? true : false);
                        uploading = YES;
                        const VkResult ended = vkEndCommandBuffer(uploadCmd);
                        if (ended != VK_SUCCESS) {
                            gm_managed_external_upload_end(&upload, ended);
                            result = ended;
                            self->_order = orderBefore;
                            break;
                        }
                        if (ranges) {
                            runCmds[0] = uploadCmd;
                            si.pCommandBuffers = runCmds;
                            si.commandBufferCount = runs[r].count + 1u;
                            if (upload.signal_sem != VK_NULL_HANDLE) {
                                sigSems[sigCount] = upload.signal_sem;
                                sigVals[sigCount++] = upload.signal_val;
                            }
                        }
                    }
                    if (sigCount > 0u) {
                        tsi.signalSemaphoreValueCount = sigCount;
                        tsi.pSignalSemaphoreValues = sigVals;
                        si.signalSemaphoreCount = sigCount;
                        si.pSignalSemaphores = sigSems;
                    }
                    if (runWaits.count > 0u || si.signalSemaphoreCount > 0u) {
                        si.pNext = &tsi;
                    }
                    if (isComp) rdna4_compute_qlock();
                    else rdna4_qlock();
                    result = (VkResult)atomic_load(&rdna4_submit_fault);
                    if (result != VK_SUCCESS) stopsQueue = YES;  // The device is quarantined.
                    if (result == VK_SUCCESS) {
                        if (RDNA4R.coreDev.bar.full_bar || RDNA4R.coreDev.bar.shared_vram_mode != GM_SHARED_VRAM_FORCE_OFF)
                            gm_wc_sfence();
                        if (r == 0 && timing.queries) earliest = rdna4_now();
                        result = vkQueueSubmit(isComp ? RDNA4R.computeQ : RDNA4R.q, 1, &si, runFence);
                        if (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST) submitted = YES;
                        if (result != VK_SUCCESS) {
                            stopsQueue = rdna4mtl4_fault_stops_queue(result, true);
                            // Nothing will signal the reserved value, so a later submit must not wait for it.
                            self->_order = orderBefore;
                        }
                        if (result == VK_SUCCESS && self->_orderSem != VK_NULL_HANDLE)
                            lastSignalVal = ord.signal_value;
                        if (result == VK_SUCCESS && r + 1u == runCount)
                            submissionEpoch = rdna4_argument_next_submission_epoch();
                    }
                    if (isComp) rdna4_compute_qunlock();
                    else rdna4_qunlock();
                    if (uploading) {
                        gm_managed_external_upload_end(&upload, result);
                        uploadSerial = upload.serial;
                    }
                }
                if (result == VK_SUCCESS)
                    atomic_store_explicit(&self->_lastSubmittedCompute, anyCompute ? 1u : 0u, memory_order_release);
            }
            if (result == VK_SUCCESS)
                for (RDNA4MTL4CommandBuffer *buffer in batch)
                    [buffer rdna4PublishSubmission:submissionEpoch
                                     syncobjHandle:self->_orderTlKhandle
                                        fenceValue:lastSignalVal];
            if (result != VK_SUCCESS) {
                for (RDNA4MTL4CommandBuffer *buffer in batch) [buffer rdna4AbortAsyncResSyncCommit];
                if (stopsQueue || rdna4mtl4_fault_stops_queue(result, false))
                    atomic_store(&self->_fault, result);
            }
            dispatch_async(self->_retirement, ^{
                VkResult retired = result;
                double times[2] = {0};
                uint64_t retiredHost = 0;
                if (retired == VK_SUCCESS) {
                    const uint64_t retireWaitNs = rdna4_is_ws()
                        ? GM_AZERO_DRAIN_BUDGET_WS_NS
                        : UINT64_C(30000000000);
                    retired = vkWaitForFences(RDNA4R.dev, 1, &fence, VK_TRUE, retireWaitNs);
                    if (retired == VK_SUCCESS) retiredHost = rdna4_now();
                }
                if (retired == VK_SUCCESS && timing.queries) rdna4_mtl4_resolve_timing(timing, earliest, retiredHost, times);
                if (retired != VK_SUCCESS) {
                    RDNA4LOG_ERR("Metal 4 commit failed (%d)", retired);
                    for (RDNA4MTL4CommandBuffer *buffer in batch) [buffer rdna4FailFences:retired];
                    if (submitted) {
                        atomic_store(&self->_fault, retired);
                        rdna4_quarantine(@[batch, retained, [NSValue valueWithPointer:fence],
                            [NSValue valueWithPointer:timing.pool], [NSValue valueWithPointer:timing.queries],
                            [NSValue valueWithPointer:uploadPool]], retired);
                    }
                }
                if (retired == VK_SUCCESS || !submitted) {
                    rdna4mtl4_timing_close(RDNA4R.dev, timing);
                    if (fence) rdna4_fence_give(fence);
                    gm_memory_pool_complete_serial(&RDNA4P.core, uploadSerial);
                    if (uploadPool) vkDestroyCommandPool(RDNA4R.dev, uploadPool, NULL);
                    for (RDNA4MTL4CommandBuffer *buffer in batch) [buffer rdna4Retire:submitted];
                }
                if (surfaceSeq) {
                    pthread_mutex_lock(&rdna4_mtl4_surfaces_lock);
                    rdna4mtl4_surface_end(&rdna4_mtl4_surfaces, surfaceSeq, surfaceOverflowed);
                    pthread_cond_broadcast(&rdna4_mtl4_surfaces_cond);
                    pthread_mutex_unlock(&rdna4_mtl4_surfaces_lock);
                }
                if (feedbackDispatch) {
                    RDNA4MTL4CommitFeedback *feedback = [[RDNA4MTL4CommitFeedback alloc] initWithResult:retired start:times[0] end:times[1]];
                    dispatch_async(self->_feedbackQueue, ^{
                        [feedbackDispatch executeBlocksWithCommitFeedback:feedback];
                    });
                }
            });
        });
    }
}

- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    // MTLSharedEvent.device is nil on macOS; reject nil events or explicit foreign devices.
    if (!event || (event.device && event.device != _device)) [NSException raise:NSInvalidArgumentException format:@"Metal 4 event belongs to a different device"];
    dispatch_async(_work, ^{
        dispatch_async(self->_retirement, ^{
            if (atomic_load(&self->_fault) == VK_SUCCESS) rdna4_event_set_value(event, value);
        });
    });
}

- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event || (event.device && event.device != _device) || !rdna4_event_is_shared(event))
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 wait requires a shared event on the same device"];
    dispatch_async(_work, ^{
        if (atomic_load(&self->_fault) == VK_SUCCESS && ![(id<MTLSharedEvent>)event waitUntilSignaledValue:value timeoutMS:60000]) {
            self->_nextCommitFault = VK_TIMEOUT;
            RDNA4LOG_ERR("Metal 4 queue waitForEvent timed out");
        }
    });
}

- (void)addResidencySet:(id<MTLResidencySet>)set {
    if (![set isKindOfClass:RDNA4ResidencySet.class] || set.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 residency set belongs to a different device"];
    @synchronized (self) { [_residency addObject:(RDNA4ResidencySet *)set]; }
}

- (void)addResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])sets count:(NSUInteger)count {
    for (NSUInteger index = 0; index < count; ++index) [self addResidencySet:sets[index]];
}

- (void)removeResidencySet:(id<MTLResidencySet>)set {
    @synchronized (self) { [_residency removeObject:(RDNA4ResidencySet *)set]; }
}

- (void)removeResidencySets:(const id<MTLResidencySet> _Nonnull[_Nonnull])sets count:(NSUInteger)count {
    @synchronized (self) {
        for (NSUInteger index = 0; index < count; ++index) [_residency removeObject:(RDNA4ResidencySet *)sets[index]];
    }
}

- (void)signalDrawable:(id<MTLDrawable>)drawable {
    (void)rdna4_mtl4_validate_drawable(drawable, _device);
    if (atomic_load(&_fault) != VK_SUCCESS) return;
    rdna4_mtl4_arm_drawable_signal(drawable, self);
    // Avoid self-deadlock if invoked from this queue's own worker or retirement queue.
    if (dispatch_get_specific(rdna4_mtl4_retire_key) == (__bridge void *)self ||
        dispatch_get_specific(rdna4_mtl4_work_key) == (__bridge void *)self)
        return;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(_work, ^{
        dispatch_async(self->_retirement, ^{
            dispatch_semaphore_signal(done);
        });
    });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(60 * NSEC_PER_SEC))) != 0) {
        RDNA4LOG_ERR("Metal 4 queue signalDrawable timed out");
    }
}

- (void)waitForDrawable:(id<MTLDrawable>)drawable {
    const uint32_t surfaceID = rdna4_mtl4_validate_drawable(drawable, _device);
    if ([drawable respondsToSelector:@selector(waitOnCommandQueue:)])
        [(id<RDNA4MTL4TexturedDrawable>)drawable waitOnCommandQueue:self];
    uint64_t waitSeq = 0;
    if (surfaceID) {
        pthread_mutex_lock(&rdna4_mtl4_surfaces_lock);
        waitSeq = rdna4mtl4_surface_wait_target(&rdna4_mtl4_surfaces, surfaceID);
        pthread_mutex_unlock(&rdna4_mtl4_surfaces_lock);
    }
    if (!waitSeq) return;
    dispatch_async(_work, ^{
        VkResult result = rdna4_mtl4_wait_surface(surfaceID, waitSeq, &self->_fault);
        if (result != VK_SUCCESS) self->_nextCommitFault = result;
    });
}
- (BOOL)rdna4DrainRetirementForSparse {
    // Runs on _work; ensures all prior submitted command buffers on this queue have retired
    // before vkQueueBindSparse mutates PRT mappings, maintaining strict Metal 4 queue order.
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(_retirement, ^{ dispatch_semaphore_signal(done); });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(60 * NSEC_PER_SEC))) != 0) {
        _nextCommitFault = VK_TIMEOUT;
        RDNA4LOG_ERR("Metal 4 sparse mapping update skipped: earlier work did not retire");
        return NO;
    }
    return atomic_load(&_fault) == VK_SUCCESS;
}

- (void)updateTextureMappings:(id<MTLTexture>)texture heap:(nullable id<MTLHeap>)heap
    operations:(const MTL4UpdateSparseTextureMappingOperation[_Nonnull])operations count:(NSUInteger)count {
    if (!count) return;
    if (!operations || ![texture isKindOfClass:RDNA4SparseTexture.class] || texture.device != _device || !texture.isSparse)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 updateTextureMappings requires a sparse texture on this device"];
    if (count > RDNA4SP_MAX_BATCH_REGIONS)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 updateTextureMappings count exceeds limit"];
    uint64_t heapPages = 0u;
    if (heap && !rdna4_sparse_heap_valid_for_device(heap, _device, &heapPages))
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 updateTextureMappings requires a Private sparse or placement heap on this device"];
    RDNA4SparseTexture *stex = (RDNA4SparseTexture *)texture;
    NSData *opsCopy = [NSData dataWithBytes:operations length:count * sizeof(*operations)];
    for (NSUInteger i = 0; i < count; ++i) {
        const MTL4UpdateSparseTextureMappingOperation op = operations[i];
        const rdna4sp_region reg = {
            .origin = { (uint64_t)op.textureRegion.origin.x, (uint64_t)op.textureRegion.origin.y, (uint64_t)op.textureRegion.origin.z },
            .size   = { (uint64_t)op.textureRegion.size.width, (uint64_t)op.textureRegion.size.height, (uint64_t)op.textureRegion.size.depth },
        };
        const uint64_t mip = (uint64_t)op.textureLevel, slice = (uint64_t)op.textureSlice;
        if (op.mode != MTLSparseTextureMappingModeMap && op.mode != MTLSparseTextureMappingModeUnmap)
            [NSException raise:NSInvalidArgumentException format:@"Invalid MTLSparseTextureMappingMode in updateTextureMappings"];
        if (reg.size.width && reg.size.height && reg.size.depth) {
            NSError *valErr = nil;
            if (![stex rdna4ValidateRegions:&reg mipLevels:&mip slices:&slice count:1u mode:op.mode error:&valErr])
                [NSException raise:NSInvalidArgumentException format:@"Invalid sparse texture region: %@", valErr.localizedDescription];
            if (heap && op.mode == MTLSparseTextureMappingModeMap) {
                const uint64_t tiles = reg.size.width * reg.size.height * reg.size.depth;
                if (!rdna4mtl4_sparse_tex_op_validate(RDNA4MTL4_SPARSE_MODE_MAP, tiles, (uint64_t)op.heapOffset, heapPages, true, 1u))
                    [NSException raise:NSInvalidArgumentException format:@"Sparse texture heapOffset exceeds heap capacity"];
            }
        }
    }
    dispatch_async(_work, ^{
        if (atomic_load(&self->_fault) != VK_SUCCESS) return;
        if (![self rdna4DrainRetirementForSparse]) return;
        const MTL4UpdateSparseTextureMappingOperation *ops = opsCopy.bytes;
        for (NSUInteger i = 0; i < count; ++i) {
            const MTL4UpdateSparseTextureMappingOperation op = ops[i];
            const rdna4sp_region reg = {
                .origin = { (uint64_t)op.textureRegion.origin.x, (uint64_t)op.textureRegion.origin.y, (uint64_t)op.textureRegion.origin.z },
                .size   = { (uint64_t)op.textureRegion.size.width, (uint64_t)op.textureRegion.size.height, (uint64_t)op.textureRegion.size.depth },
            };
            NSError *bindErr = nil;
            if (![stex rdna4ExecutePlacementTextureUpdate:op.mode region:reg mipLevel:(uint64_t)op.textureLevel
                                                    slice:(uint64_t)op.textureSlice heap:heap
                                               heapOffset:(uint64_t)op.heapOffset error:&bindErr]) {
                self->_nextCommitFault = VK_ERROR_UNKNOWN;
                RDNA4LOG_ERR("Metal 4 updateTextureMappings failed: %s", bindErr.localizedDescription.UTF8String ?: "unknown");
                break;
            }
        }
    });
}

- (void)copyTextureMappingsFromTexture:(id<MTLTexture>)source toTexture:(id<MTLTexture>)destination
    operations:(const MTL4CopySparseTextureMappingOperation[_Nonnull])operations count:(NSUInteger)count {
    if (!count) return;
    if (!operations ||
        ![source isKindOfClass:RDNA4SparseTexture.class] || source.device != _device || !source.isSparse ||
        ![destination isKindOfClass:RDNA4SparseTexture.class] || destination.device != _device || !destination.isSparse)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 copyTextureMappings requires sparse textures on this device"];
    if (count > RDNA4SP_MAX_BATCH_REGIONS)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 copyTextureMappings count exceeds limit"];
    RDNA4SparseTexture *srcTex = (RDNA4SparseTexture *)source;
    RDNA4SparseTexture *dstTex = (RDNA4SparseTexture *)destination;
    NSData *opsCopy = [NSData dataWithBytes:operations length:count * sizeof(*operations)];
    dispatch_async(_work, ^{
        if (atomic_load(&self->_fault) != VK_SUCCESS) return;
        if (![self rdna4DrainRetirementForSparse]) return;
        const MTL4CopySparseTextureMappingOperation *ops = opsCopy.bytes;
        rdna4sp_region *sRegs = (rdna4sp_region *)calloc(count, sizeof(*sRegs));
        uint64_t *sLvls = (uint64_t *)calloc(count, sizeof(*sLvls));
        uint64_t *sSls  = (uint64_t *)calloc(count, sizeof(*sSls));
        rdna4sp_origin *dOrigs = (rdna4sp_origin *)calloc(count, sizeof(*dOrigs));
        uint64_t *dLvls = (uint64_t *)calloc(count, sizeof(*dLvls));
        uint64_t *dSls  = (uint64_t *)calloc(count, sizeof(*dSls));
        if (!sRegs || !sLvls || !sSls || !dOrigs || !dLvls || !dSls) {
            self->_nextCommitFault = VK_ERROR_OUT_OF_HOST_MEMORY;
        } else {
            for (NSUInteger i = 0; i < count; ++i) {
                sRegs[i] = (rdna4sp_region){
                    .origin = { (uint64_t)ops[i].sourceRegion.origin.x, (uint64_t)ops[i].sourceRegion.origin.y, (uint64_t)ops[i].sourceRegion.origin.z },
                    .size   = { (uint64_t)ops[i].sourceRegion.size.width, (uint64_t)ops[i].sourceRegion.size.height, (uint64_t)ops[i].sourceRegion.size.depth },
                };
                sLvls[i] = (uint64_t)ops[i].sourceLevel;
                sSls[i]  = (uint64_t)ops[i].sourceSlice;
                dOrigs[i] = (rdna4sp_origin){ (uint64_t)ops[i].destinationOrigin.x, (uint64_t)ops[i].destinationOrigin.y, (uint64_t)ops[i].destinationOrigin.z };
                dLvls[i] = (uint64_t)ops[i].destinationLevel;
                dSls[i]  = (uint64_t)ops[i].destinationSlice;
            }
            NSError *copyErr = nil;
            if (![dstTex rdna4CopySparseMappingsFrom:srcTex srcRegions:sRegs srcLevels:sLvls srcSlices:sSls
                                          dstOrigins:dOrigs dstLevels:dLvls dstSlices:dSls count:count error:&copyErr]) {
                self->_nextCommitFault = VK_ERROR_UNKNOWN;
                RDNA4LOG_ERR("Metal 4 copyTextureMappings failed: %s", copyErr.localizedDescription.UTF8String ?: "unknown");
            }
        }
        free(sRegs); free(sLvls); free(sSls); free(dOrigs); free(dLvls); free(dSls);
    });
}

- (void)updateBufferMappings:(id<MTLBuffer>)buffer heap:(nullable id<MTLHeap>)heap
    operations:(const MTL4UpdateSparseBufferMappingOperation[_Nonnull])operations count:(NSUInteger)count {
    if (!count) return;
    if (!operations || ![buffer isKindOfClass:RDNA4SparseBuffer.class] || buffer.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 updateBufferMappings requires a sparse buffer on this device"];
    if (count > RDNA4SP_MAX_BATCH_REGIONS)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 updateBufferMappings count exceeds limit"];
    RDNA4SparseBuffer *sbuf = (RDNA4SparseBuffer *)buffer;
    for (NSUInteger i = 0; i < count; ++i) {
        NSError *valErr = nil;
        if (![sbuf rdna4ValidateSparseUpdateMode:operations[i].mode range:operations[i].bufferRange
                                            heap:heap heapOffset:operations[i].heapOffset error:&valErr])
            [NSException raise:NSInvalidArgumentException format:@"Invalid sparse buffer mapping: %@", valErr.localizedDescription];
    }
    NSData *opsCopy = [NSData dataWithBytes:operations length:count * sizeof(*operations)];
    dispatch_async(_work, ^{
        if (atomic_load(&self->_fault) != VK_SUCCESS) return;
        if (![self rdna4DrainRetirementForSparse]) return;
        const MTL4UpdateSparseBufferMappingOperation *ops = opsCopy.bytes;
        for (NSUInteger i = 0; i < count; ++i) {
            NSError *bindErr = nil;
            if (![sbuf rdna4UpdateSparseRange:ops[i].bufferRange mode:ops[i].mode
                                         heap:heap heapOffset:ops[i].heapOffset error:&bindErr]) {
                self->_nextCommitFault = VK_ERROR_UNKNOWN;
                RDNA4LOG_ERR("Metal 4 updateBufferMappings failed: %s", bindErr.localizedDescription.UTF8String ?: "unknown");
                break;
            }
        }
    });
}

- (void)copyBufferMappingsFromBuffer:(id<MTLBuffer>)source toBuffer:(id<MTLBuffer>)destination
    operations:(const MTL4CopySparseBufferMappingOperation[_Nonnull])operations count:(NSUInteger)count {
    if (!count) return;
    if (!operations ||
        ![source isKindOfClass:RDNA4SparseBuffer.class] || source.device != _device ||
        ![destination isKindOfClass:RDNA4SparseBuffer.class] || destination.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 copyBufferMappings requires sparse buffers on this device"];
    if (count > RDNA4SP_MAX_BATCH_REGIONS)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 copyBufferMappings count exceeds limit"];
    RDNA4SparseBuffer *srcBuf = (RDNA4SparseBuffer *)source;
    RDNA4SparseBuffer *dstBuf = (RDNA4SparseBuffer *)destination;
    for (NSUInteger i = 0; i < count; ++i) {
        NSError *valErr = nil;
        if (![dstBuf rdna4ValidateSparseCopyFrom:srcBuf sourceRange:operations[i].sourceRange
                               destinationOffset:operations[i].destinationOffset error:&valErr])
            [NSException raise:NSInvalidArgumentException format:@"Invalid sparse buffer copy: %@", valErr.localizedDescription];
    }
    NSData *opsCopy = [NSData dataWithBytes:operations length:count * sizeof(*operations)];
    dispatch_async(_work, ^{
        if (atomic_load(&self->_fault) != VK_SUCCESS) return;
        if (![self rdna4DrainRetirementForSparse]) return;
        const MTL4CopySparseBufferMappingOperation *ops = opsCopy.bytes;
        for (NSUInteger i = 0; i < count; ++i) {
            NSError *copyErr = nil;
            if (![dstBuf rdna4CopySparseRange:ops[i].sourceRange fromBuffer:srcBuf
                                     toOffset:ops[i].destinationOffset error:&copyErr]) {
                self->_nextCommitFault = VK_ERROR_UNKNOWN;
                RDNA4LOG_ERR("Metal 4 copyBufferMappings failed: %s", copyErr.localizedDescription.UTF8String ?: "unknown");
                break;
            }
        }
    });
}
@end

@implementation RDNA4MTL4ArgumentTable {
    rdna4mtl4_arguments _arguments;
    _Atomic uint64_t _generation;
}

- (nullable instancetype)initWithDevice:(nonnull id<MTLDevice>)device
                             descriptor:(nullable MTL4ArgumentTableDescriptor *)descriptor
                                  error:(NSError * _Nullable * _Nullable)error {
    if (!(self = [super init])) return nil;
    if (!descriptor || !rdna4mtl4_arguments_init(&_arguments, descriptor.maxBufferBindCount,
            descriptor.maxTextureBindCount, descriptor.maxSamplerStateBindCount,
            descriptor.initializeBindings, descriptor.supportAttributeStrides)) {
        if (error) *error = rdna4_err(1, @"Invalid Metal 4 argument table descriptor");
        return nil;
    }
    atomic_init(&_generation, _arguments.generation);
    _device = device;
    _label = [descriptor.label copy];
    return self;
}

- (void)rdna4Write:(rdna4mtl4_binding)binding atIndex:(NSUInteger)index {
    @synchronized (self) {
        if (!rdna4mtl4_argument_write(&_arguments, index, binding))
            [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 argument binding at index %lu", (unsigned long)index];
        atomic_store_explicit(&_generation, _arguments.generation, memory_order_release);
    }
}

- (uint64_t)rdna4Generation {
    return atomic_load_explicit(&_generation, memory_order_acquire);
}

- (BOOL)rdna4HasTextureCapacity {
    return _arguments.textures > 0;
}

- (void)setAddress:(MTLGPUAddress)address atIndex:(NSUInteger)index {
    [self rdna4Write:(rdna4mtl4_binding){RDNA4MTL4_ADDRESS, address, 0} atIndex:index];
}

- (void)setAddress:(MTLGPUAddress)address attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    [self rdna4Write:(rdna4mtl4_binding){RDNA4MTL4_ADDRESS_STRIDED, address, stride} atIndex:index];
}

- (void)setResource:(MTLResourceID)resource atBufferIndex:(NSUInteger)index {
    [self rdna4Write:(rdna4mtl4_binding){RDNA4MTL4_BUFFER_RESOURCE, resource._impl, 0} atIndex:index];
}

- (void)setTexture:(MTLResourceID)resource atIndex:(NSUInteger)index {
    [self rdna4Write:(rdna4mtl4_binding){RDNA4MTL4_TEXTURE, resource._impl, 0} atIndex:index];
}

- (void)setSamplerState:(MTLResourceID)resource atIndex:(NSUInteger)index {
    [self rdna4Write:(rdna4mtl4_binding){RDNA4MTL4_SAMPLER, resource._impl, 0} atIndex:index];
}

- (rdna4mtl4_arguments)rdna4Snapshot {
    @synchronized (self) { return _arguments; }
}
@end

GARNET_INTERNAL BOOL rdna4_mtl4_commands_available(NSError * _Nullable * _Nullable error) {
    unsigned paths = rdna4g_vulkan14_requests(rdna4_is_ws(), NULL, NULL, getenv("GARNET_METAL4"));
    if (!(paths & RDNA4G_VK14_METAL4)) {
        if (error) *error = rdna4_err(1, @"Metal 4 is disabled");
        return NO;
    }
    if (!rdna4_radv_open(error)) return NO;
    if (!(RDNA4R.vulkan14Paths & RDNA4G_VK14_METAL4)) {
        if (error) *error = rdna4_err(1, @"Metal 4 requires Vulkan 1.4 command support");
        return NO;
    }
    return YES;
}

@implementation GarnetDevice (GarnetMetal4)
- (uint64_t)queryTimestampFrequency API_AVAILABLE(macos(26.0)) {
    if (!rdna4_radv_open(NULL) || !RDNA4R.timestampValidBits || !(RDNA4R.timestampPeriod > 0.0f)) return 0;
    return (uint64_t)llround(1e9 / (double)RDNA4R.timestampPeriod);
}

- (NSUInteger)sizeOfCounterHeapEntry:(MTL4CounterHeapType)type API_AVAILABLE(macos(26.0)) {
    return type == MTL4CounterHeapTypeTimestamp ? sizeof(MTL4TimestampHeapEntry) : 0;
}

- (nullable id<MTL4CounterHeap>)newCounterHeapWithDescriptor:(MTL4CounterHeapDescriptor *)descriptor
    error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    if (!rdna4_mtl4_commands_available(error)) return nil;
    const NSUInteger count = descriptor.count;
    if (descriptor.type != MTL4CounterHeapTypeTimestamp || !count || count > UINT32_MAX) {
        if (error) *error = rdna4_err(1, @"Invalid Metal 4 counter heap descriptor");
        return nil;
    }
    RDNA4MTL4CounterHeap *heap = [[RDNA4MTL4CounterHeap alloc] initWithDevice:(id<MTLDevice>)self count:count];
    if (!heap && error) *error = rdna4_err(1, @"Cannot allocate Metal 4 timestamp heap");
    return heap;
}

- (nullable id<MTL4CommandAllocator>)newCommandAllocator API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(NULL)) return nil;
    return [[RDNA4MTL4CommandAllocator alloc] initWithDevice:(id<MTLDevice>)self descriptor:nil];
}

- (nullable id<MTL4CommandAllocator>)newCommandAllocatorWithDescriptor:(nonnull MTL4CommandAllocatorDescriptor *)descriptor
                                                                 error:(NSError * _Nullable * _Nullable)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    if (!rdna4_mtl4_commands_available(error)) return nil;
    id<MTL4CommandAllocator> allocator = [[RDNA4MTL4CommandAllocator alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor];
    if (!allocator && error) *error = rdna4_err(1, @"Cannot create Metal 4 Vulkan command pool");
    return allocator;
}

- (nullable id<MTL4CommandBuffer>)newCommandBuffer API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(NULL)) return nil;
    return [[RDNA4MTL4CommandBuffer alloc] initWithDevice:(id<MTLDevice>)self];
}

- (nullable id<MTL4CommandQueue>)newMTL4CommandQueue API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(NULL)) return nil;
    return [[RDNA4MTL4CommandQueue alloc] initWithDevice:(id<MTLDevice>)self descriptor:nil];
}

- (nullable id<MTL4CommandQueue>)newMTL4CommandQueueWithDescriptor:(MTL4CommandQueueDescriptor *)descriptor
    error:(NSError * _Nullable * _Nullable)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    if (!rdna4_mtl4_commands_available(error)) return nil;
    id<MTL4CommandQueue> queue = [[RDNA4MTL4CommandQueue alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor];
    if (!queue && error) *error = rdna4_err(1, @"Cannot create Metal 4 command queue");
    return queue;
}

- (nullable id<MTL4ArgumentTable>)newArgumentTableWithDescriptor:(nonnull MTL4ArgumentTableDescriptor *)descriptor
                                                         error:(NSError * _Nullable * _Nullable)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    if (!rdna4_mtl4_commands_available(error)) return nil;
    return [[RDNA4MTL4ArgumentTable alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor error:error];
}

- (nullable id<MTLBuffer>)newBufferWithLength:(NSUInteger)length
                                      options:(MTLResourceOptions)options
                      placementSparsePageSize:(MTLSparsePageSize)placementSparsePageSize API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(NULL)) return nil;
    NSError *err = nil;
    id buf = rdna4_sparse_buffer_new(self, length, options, (NSInteger)placementSparsePageSize, &err);
    if (!buf && err) RDNA4LOG_WARN("newBufferWithLength:placementSparsePageSize: failed: %s", err.localizedDescription.UTF8String ?: "?");
    return buf;
}

@end
NS_ASSUME_NONNULL_END
#endif
