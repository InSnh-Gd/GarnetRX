// SPDX-License-Identifier: MIT
// Metal 4 compute encoder, command buffer and queue commands.
#import "gm_native_objc_mtl4_internal.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_drawable.h"
#import "gm_native_objc_sync.h"

#include "gm_native_objc_mtl4_barrier_pure.h"

#import <QuartzCore/CAMetalLayer.h>

using gm::native::mtl::make_native_objc_error;

namespace gm::native::mtl {
bool place_imageblock(ComputeDispatchItem &item, uint8_t *table) {
    if (!item.imageblockStride) return true;
    const uint32_t width = item.imageblockSize[0] ? item.imageblockSize[0] : item.local[0];
    const uint32_t height = item.imageblockSize[1] ? item.imageblockSize[1] : item.local[1] * item.local[2];
    const uint32_t base = (item.imageblockBase + item.dynamicLdsBytes + 15u) & ~15u;
    const uint64_t end = base + uint64_t{width} * height * item.imageblockStride;
    if (end > GM_NATIVE_GFX12_MAX_LDS_BYTES || !table) return false;
    const uint32_t params[3] = {width, height, base};
    std::memcpy(table + GM_NATIVE_STAGE_TABLE_IMAGEBLOCK_BASE, params, sizeof(params));
    item.dynamicLdsBytes = static_cast<uint32_t>(end) - item.imageblockBase;
    return true;
}

NSError *resolve_indirect_thread_dispatches(std::vector<ComputeDispatchItem> &dispatches) {
    for (auto it = dispatches.begin(); it != dispatches.end();) {
        ComputeDispatchItem &item = *it;
        if (item.indirectRegion) {
            if (!item.indirectRegion.contents || !item.imageTableCpu)
                return make_native_objc_error(4, @"the indirect stage-in region is not readable");
            std::memcpy(item.imageTableCpu + ComputeImageTable::stageInRegionOffset,
                        item.indirectRegion.contents, sizeof(MTLStageInRegionIndirectArguments));
            item.indirectRegion = nil;
        }
        if (!item.indirectThreads) {
            ++it;
            continue;
        }
        MTLDispatchThreadsIndirectArguments args{};
        if (!item.indirectThreads.contents)
            return make_native_objc_error(4, @"indirect dispatch arguments are not readable");
        std::memcpy(&args, item.indirectThreads.contents, sizeof(args));
        if (!args.threadsPerGrid[0] || !args.threadsPerGrid[1] || !args.threadsPerGrid[2]) {
            it = dispatches.erase(it);
            continue;
        }
        bool nonUniform = false;
        std::string err;
        if (validate_dispatch_threads(args.threadsPerGrid[0], args.threadsPerGrid[1], args.threadsPerGrid[2],
                                      args.threadsPerThreadgroup[0], args.threadsPerThreadgroup[1],
                                      args.threadsPerThreadgroup[2], item.threadLimit, nonUniform,
                                      err) != MtlStatus::Ok)
            return make_native_objc_error(5, @(err.c_str()));
        for (int i = 0; i < 3; ++i) {
            item.local[i] = args.threadsPerThreadgroup[i];
            item.grid[i] = args.threadsPerGrid[i];
            item.groups[i] = static_cast<uint32_t>(
                (uint64_t(item.grid[i]) + item.local[i] - 1u) / item.local[i]);
        }
        item.isNonUniform = nonUniform;
        if (item.imageTableCpu) {
            std::memcpy(item.imageTableCpu + ComputeImageTable::numGroupsOffset, item.groups,
                        sizeof(item.groups));
            std::memcpy(item.imageTableCpu + ComputeImageTable::localSizeOffset, item.local,
                        sizeof(item.local));
            std::memcpy(item.imageTableCpu + GM_NATIVE_STAGE_TABLE_GRID_SIZE_BASE, item.grid,
                        sizeof(item.grid));
        }
        if (!place_imageblock(item, item.imageTableCpu))
            return make_native_objc_error(5, @"the imageblock does not fit into threadgroup memory");
        item.indirectThreads = nil;
        ++it;
    }
    return nil;
}
} // namespace gm::native::mtl

GarnetNativeBuffer *gm_mtl4_buffer_for_address(GarnetDevice *device, uint64_t address,
                                               uint64_t length, NSUInteger *offset,
                                               uint64_t *remaining) {
    auto core = [device gmDeviceCore];
    if (!core || !address) return nil;
    GarnetNativeBuffer *owner = nil;
    {
        std::lock_guard<std::mutex> guard(core->bufferMutex);
        auto it = core->buffers.upper_bound(address);
        if (it != core->buffers.begin()) owner = (--it)->second.buffer;
    }
    if (!owner || owner.device != device ||
        address - owner.gpuAddress >= owner.length)
        return nil;
    const uint64_t at = address - owner.gpuAddress;
    const uint64_t left = owner.length - at;
    if (length != UINT64_MAX && length > left) return nil;
    if (offset) *offset = static_cast<NSUInteger>(at);
    if (remaining) *remaining = length == UINT64_MAX ? left : length;
    return owner;
}

BOOL gm_mtl4_valid_barrier(NSUInteger after, NSUInteger before, NSUInteger visibility) {
    return gm::native::mtl::validate_mtl4_barrier_args(after, before, visibility) ? YES : NO;
}

namespace {
/* Timestamps are kept as raw GPU ticks written by GFX12 RELEASE_MEM(BOTTOM_OF_PIPE_TS),
 * matching queryTimestampFrequency. */
bool append_timestamp(GarnetNativeCommandBuffer *cb, GarnetDevice *device, id heapObject,
                      NSUInteger index) {
    auto *heap = static_cast<GarnetNativeMTL4CounterHeap *>(heapObject);
    const uint64_t dstVA = [heap isKindOfClass:GarnetNativeMTL4CounterHeap.class]
        ? [heap gmSlotGpuVA:index] : 0ull;
    if (![heap isKindOfClass:GarnetNativeMTL4CounterHeap.class] || heap.device != device ||
        index >= heap.count || !dstVA || (dstVA & 7ull) != 0ull) {
        [cb gmRecordEncodeError:make_native_objc_error(5, @"invalid counter heap or index")];
        return false;
    }
    [cb gmRetainInFlight:heap];
    [cb gmAppendSampleTimestamp:nil sampleIndex:0 dstGpuVA:dstVA invL2:YES];
    return true;
}
} // namespace

API_AVAILABLE(macos(26.0))
@implementation GarnetNativeMTL4ComputeCommandEncoder (Commands)

- (id)commandBuffer { return _cmdBuf; }
- (NSUInteger)stages { return MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure; }

/* Debug groups only label captures. */
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= 31) {
        [_innerCB gmRecordEncodeError:make_native_objc_error(5, @"invalid threadgroup memory index")];
        return;
    }
    _tgLengths[index] = length;
    [_innerCompute setThreadgroupMemoryLength:length atIndex:index];
}

/* ---- Indirect dispatch ---- */

- (void)dispatchThreadgroupsWithIndirectBuffer:(MTLGPUAddress)address
                         threadsPerThreadgroup:(MTLSize)local {
    if (_ended) return;
    NSUInteger offset = 0;
    GarnetNativeBuffer *args = gm_mtl4_buffer_for_address(
        self.device, address, sizeof(MTLDispatchThreadgroupsIndirectArguments), &offset, nullptr);
    if (!args) {
        [_innerCB gmRecordEncodeError:make_native_objc_error(5, @"invalid Metal 4 indirect argument address")];
        return;
    }
    [self dispatchThreadgroupsWithIndirectBuffer:args indirectBufferOffset:offset threadsPerThreadgroup:local];
}

- (void)dispatchThreadsWithIndirectBuffer:(MTLGPUAddress)address {
    if (_ended) return;
    if (!_pipeline || !_argTable || _pipeline.isWmmaGemm) {
        [_innerCB gmRecordEncodeError:make_native_objc_error(
            4, @"indirect thread dispatch needs a compute kernel and an argument table")];
        return;
    }
    NSUInteger offset = 0;
    GarnetNativeBuffer *args = gm_mtl4_buffer_for_address(
        self.device, address, sizeof(MTLDispatchThreadsIndirectArguments), &offset, nullptr);
    if (!args || (offset & 3u)) {
        [_innerCB gmRecordEncodeError:make_native_objc_error(5, @"invalid Metal 4 indirect argument address")];
        return;
    }
    if ([self gmBindComputePipeline]) [_innerCompute gmDispatchThreadsFromArguments:args offset:offset];
}

/* ---- Indirect command buffers ---- */

/* Commands may inherit the pipeline, the buffers, both or neither. */
- (BOOL)gmBindForCommands {
    if (_pipeline && _argTable) return [self gmBindComputePipeline];
    if (!_innerCompute) {
        _boundBufferMask = 0;
        _innerCompute = [_innerCB computeCommandEncoder];
        if (_pipeline && [_pipeline gmWrapped]) [_innerCompute setComputePipelineState:[_pipeline gmWrapped]];
        for (const auto &[index, length] : _tgLengths)
            [_innerCompute setThreadgroupMemoryLength:length atIndex:index];
    }
    for (NSUInteger i = 0; _argTable && i < gm::native::kNativeMtl4MaxBindings; ++i) {
        GarnetNativeBuffer *buffer = [_argTable gmBufferAtIndex:i];
        if (buffer)
            [_innerCompute setBuffer:buffer offset:[_argTable gmTable].address_at(i) - buffer.gpuAddress atIndex:i];
    }
    return _innerCompute != nil;
}

- (void)executeCommandsInBuffer:(id)icb withRange:(NSRange)range {
    if (_ended || ![self gmBindForCommands]) return;
    [_innerCompute executeCommandsInBuffer:icb withRange:range];
}

- (void)executeCommandsInBuffer:(id)icb indirectBuffer:(MTLGPUAddress)address {
    if (_ended) return;
    NSUInteger offset = 0;
    GarnetNativeBuffer *range = gm_mtl4_buffer_for_address(
        self.device, address, sizeof(MTLIndirectCommandBufferExecutionRange), &offset, nullptr);
    if (!range) {
        [_innerCB gmRecordEncodeError:make_native_objc_error(5, @"invalid execution range address")];
        return;
    }
    if ([self gmBindForCommands])
        [_innerCompute executeCommandsInBuffer:icb indirectBuffer:range indirectBufferOffset:offset];
}

/* ---- Barriers ---- */

- (void)gmBarrierKind:(gm::native::mtl::Mtl4BarrierKind)kind
                after:(NSUInteger)after before:(NSUInteger)before
           visibility:(NSUInteger)visibility {
    if (_ended) return;
    if (!gm_mtl4_valid_barrier(after, before, visibility)) {
        [_innerCB gmRecordEncodeError:make_native_objc_error(5, @"invalid Metal 4 barrier stages")];
        return;
    }
    const auto plan = gm::native::mtl::plan_stage_barrier_for_compute(kind, after, before, visibility);
    if (plan.emit_now) [_innerCB gmAppendBarrier];
    if (plan.drain_at_end) _drainAfter = YES;
}

- (void)barrierAfterEncoderStages:(NSUInteger)after beforeEncoderStages:(NSUInteger)before
                visibilityOptions:(NSUInteger)visibility {
    [self gmBarrierKind:gm::native::mtl::Mtl4BarrierKind::IntraEncoder
                  after:after before:before visibility:visibility];
}
- (void)barrierAfterQueueStages:(NSUInteger)after beforeStages:(NSUInteger)before
              visibilityOptions:(NSUInteger)visibility {
    [self gmBarrierKind:gm::native::mtl::Mtl4BarrierKind::AfterQueue
                  after:after before:before visibility:visibility];
}
- (void)barrierAfterStages:(NSUInteger)after beforeQueueStages:(NSUInteger)before
         visibilityOptions:(NSUInteger)visibility {
    [self gmBarrierKind:gm::native::mtl::Mtl4BarrierKind::BeforeQueue
                  after:after before:before visibility:visibility];
}

/* ---- Direct inline blit commands and layout hints (no compute encoder split) ---- */

/* Storage layouts are coherent for both CPU and GPU access; hints never split compute. */
- (void)optimizeContentsForCPUAccess:(id)texture { (void)texture; }
- (void)optimizeContentsForGPUAccess:(id)texture { (void)texture; }
- (void)optimizeContentsForCPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)texture; (void)slice; (void)level;
}
- (void)optimizeContentsForGPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)texture; (void)slice; (void)level;
}
- (void)optimizeIndirectCommandBuffer:(id)buffer withRange:(NSRange)range {
    (void)buffer; (void)range;
}
- (void)optimizeContentsForTexture:(id)texture readAccessPattern:(NSInteger)pattern
                      readAccessor:(NSInteger)accessor {
    (void)texture; (void)pattern; (void)accessor;
}
- (void)optimizeContentsForTexture:(id)texture readAccessPattern:(NSInteger)pattern
                      readAccessor:(NSInteger)accessor slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)texture; (void)pattern; (void)accessor; (void)slice; (void)level;
}

- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
               options:(MTLBlitOption)options {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit copyFromBuffer:sourceBuffer sourceOffset:sourceOffset
        sourceBytesPerRow:sourceBytesPerRow sourceBytesPerImage:sourceBytesPerImage
        sourceSize:sourceSize toTexture:destinationTexture
        destinationSlice:destinationSlice destinationLevel:destinationLevel
        destinationOrigin:destinationOrigin options:options];
}

- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
                options:(MTLBlitOption)options {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit copyFromTexture:sourceTexture sourceSlice:sourceSlice
        sourceLevel:sourceLevel sourceOrigin:sourceOrigin
        sourceSize:sourceSize toBuffer:destinationBuffer
        destinationOffset:destinationOffset destinationBytesPerRow:destinationBytesPerRow
        destinationBytesPerImage:destinationBytesPerImage options:options];
}

- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
                options:(MTLBlitOption)options {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit copyFromTexture:sourceTexture sourceSlice:sourceSlice
        sourceLevel:sourceLevel sourceOrigin:sourceOrigin
        sourceSize:sourceSize toTexture:destinationTexture
        destinationSlice:destinationSlice destinationLevel:destinationLevel
        destinationOrigin:destinationOrigin options:options];
}

- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
              toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
             sliceCount:(NSUInteger)sliceCount
             levelCount:(NSUInteger)levelCount {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit copyFromTexture:sourceTexture sourceSlice:sourceSlice sourceLevel:sourceLevel
                toTexture:destinationTexture destinationSlice:destinationSlice
         destinationLevel:destinationLevel sliceCount:sliceCount levelCount:levelCount];
}

- (void)copyFromTexture:(id)sourceTexture toTexture:(id)destinationTexture {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit copyFromTexture:sourceTexture toTexture:destinationTexture];
}

- (void)copyIndirectCommandBuffer:(id)source
                      sourceRange:(NSRange)range
                      destination:(id)destination
                 destinationIndex:(NSUInteger)destinationIndex {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit copyIndirectCommandBuffer:source sourceRange:range
                        destination:destination destinationIndex:destinationIndex];
}

- (void)resetCommandsInBuffer:(id)icb withRange:(NSRange)range {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit resetCommandsInBuffer:icb withRange:range];
}

- (void)generateMipmapsForTexture:(id)texture {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit generateMipmapsForTexture:texture];
}

/* ---- Acceleration structures ---- */

- (nullable GarnetNativeAccelerationStructureCommandEncoder *)gmBeginAcceleration {
    if (_ended || !_innerCB) return nil;
    return [[GarnetNativeAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:_innerCB
                                                                                   device:self.device];
}

- (nullable GarnetNativeBuffer *)gmScratch:(MTL4BufferRange)range offset:(NSUInteger *)offset {
    GarnetNativeBuffer *scratch = gm_mtl4_buffer_for_address(
        self.device, range.bufferAddress, range.length, offset, nullptr);
    if (!scratch) [_innerCB gmRecordEncodeError:make_native_objc_error(5, @"invalid scratch range")];
    return scratch;
}

- (void)buildAccelerationStructure:(id)structure
                        descriptor:(MTL4AccelerationStructureDescriptor *)descriptor
                     scratchBuffer:(MTL4BufferRange)range API_AVAILABLE(macos(26.0)) {
    NSError *error = nil;
    MTLAccelerationStructureDescriptor *converted = gm_mtl4_as_descriptor(self.device, descriptor, YES, &error);
    NSUInteger offset = 0;
    GarnetNativeBuffer *scratch = [self gmScratch:range offset:&offset];
    if (!converted) [_innerCB gmRecordEncodeError:error];
    if (!converted || !scratch) return;
    GarnetNativeAccelerationStructureCommandEncoder *encoder = [self gmBeginAcceleration];
    [encoder buildAccelerationStructure:structure descriptor:converted
                          scratchBuffer:scratch scratchBufferOffset:offset];
    [encoder endEncoding];
}

- (void)refitAccelerationStructure:(id)source
                        descriptor:(MTL4AccelerationStructureDescriptor *)descriptor
                       destination:(nullable id)destination
                     scratchBuffer:(MTL4BufferRange)range
                           options:(NSUInteger)options API_AVAILABLE(macos(26.0)) {
    NSError *error = nil;
    MTLAccelerationStructureDescriptor *converted = gm_mtl4_as_descriptor(self.device, descriptor, YES, &error);
    NSUInteger offset = 0;
    GarnetNativeBuffer *scratch = [self gmScratch:range offset:&offset];
    if (!converted) [_innerCB gmRecordEncodeError:error];
    if (!converted || !scratch) return;
    GarnetNativeAccelerationStructureCommandEncoder *encoder = [self gmBeginAcceleration];
    [encoder refitAccelerationStructure:source descriptor:converted destination:destination
                          scratchBuffer:scratch scratchBufferOffset:offset options:options];
    [encoder endEncoding];
}

- (void)refitAccelerationStructure:(id)source
                        descriptor:(MTL4AccelerationStructureDescriptor *)descriptor
                       destination:(nullable id)destination
                     scratchBuffer:(MTL4BufferRange)range API_AVAILABLE(macos(26.0)) {
    [self refitAccelerationStructure:source descriptor:descriptor destination:destination
                       scratchBuffer:range options:0];
}

- (void)copyAccelerationStructure:(id)source toAccelerationStructure:(id)destination {
    GarnetNativeAccelerationStructureCommandEncoder *encoder = [self gmBeginAcceleration];
    [encoder copyAccelerationStructure:source toAccelerationStructure:destination];
    [encoder endEncoding];
}

- (void)copyAndCompactAccelerationStructure:(id)source toAccelerationStructure:(id)destination {
    GarnetNativeAccelerationStructureCommandEncoder *encoder = [self gmBeginAcceleration];
    [encoder copyAndCompactAccelerationStructure:source toAccelerationStructure:destination];
    [encoder endEncoding];
}

- (void)writeCompactedAccelerationStructureSize:(id)structure toBuffer:(MTL4BufferRange)range {
    NSUInteger offset = 0;
    uint64_t available = 0;
    GarnetNativeBuffer *buffer = gm_mtl4_buffer_for_address(
        self.device, range.bufferAddress, range.length, &offset, &available);
    if (!buffer || available < sizeof(uint64_t) || (offset & 3u)) {
        [_innerCB gmRecordEncodeError:make_native_objc_error(5, @"invalid compacted size range")];
        return;
    }
    GarnetNativeAccelerationStructureCommandEncoder *encoder = [self gmBeginAcceleration];
    [encoder writeCompactedAccelerationStructureSize:structure toBuffer:buffer offset:offset
                                        sizeDataType:MTLDataTypeULong];
    [encoder endEncoding];
}

- (void)writeTimestampWithGranularity:(NSUInteger)granularity
                             intoHeap:(id)counterHeap
                              atIndex:(NSUInteger)index {
    (void)granularity;
    if (_ended) return;
    append_timestamp(_innerCB, self.device, counterHeap, index);
}
@end

API_AVAILABLE(macos(26.0))
@implementation GarnetNativeMTL4CommandBuffer (Counters)

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}

- (GarnetNativeCommandBuffer *)gmCounterBuffer {
    GarnetNativeCommandBuffer *cb = [self gmRecordingBuffer];
    if (!cb) [NSException raise:NSInternalInconsistencyException format:@"command buffer not recording"];
    return cb;
}

- (void)writeTimestampIntoHeap:(id)counterHeap atIndex:(NSUInteger)index {
    append_timestamp([self gmCounterBuffer], self.device, counterHeap, index);
}

- (void)resolveCounterHeap:(id)counterHeap
                 withRange:(NSRange)range
                intoBuffer:(MTL4BufferRange)destination
                 waitFence:(nullable id)waitFence
               updateFence:(nullable id)updateFence {
    GarnetNativeCommandBuffer *cb = [self gmCounterBuffer];
    auto *heap = static_cast<GarnetNativeMTL4CounterHeap *>(counterHeap);
    NSUInteger offset = 0;
    uint64_t available = 0;
    GarnetNativeBuffer *buffer = gm_mtl4_buffer_for_address(
        self.device, destination.bufferAddress, destination.length, &offset, &available);
    if (![heap isKindOfClass:GarnetNativeMTL4CounterHeap.class] || heap.device != self.device ||
        ![heap gmBuffer] || range.location > heap.count || range.length > heap.count - range.location ||
        !buffer || (offset & 7u) || range.length * sizeof(uint64_t) > available) {
        [cb gmRecordEncodeError:make_native_objc_error(5, @"invalid counter heap resolve range")];
        return;
    }
    if (!range.length) return;
    /* Later work does not wait for the end-of-pipe write of a timestamp. */
    [cb gmAppendExternalBatch:^NSError * { return nil; }];
    GarnetNativeBlitCommandEncoder *blit = [cb blitCommandEncoder];
    if (waitFence) [blit waitForFence:waitFence];
    [blit copyFromBuffer:[heap gmBuffer] sourceOffset:range.location * sizeof(uint64_t)
                toBuffer:buffer destinationOffset:offset size:range.length * sizeof(uint64_t)];
    if (updateFence) [blit updateFence:updateFence];
    [blit endEncoding];
}
@end

@protocol GarnetQueueSyncedDrawable
- (void)waitOnCommandQueue:(id)queue;
- (void)signalOnCommandQueue:(id)queue;
@end

@implementation GarnetNativeMTL4CommandQueue (Presentation)

/* Usually QuartzCore's own CAMetalDrawable; GarnetNativeDrawable only without a CAMetalLayer. */
- (void)gmCheckDrawable:(id)drawable {
    if (!drawable) [NSException raise:NSInvalidArgumentException format:@"drawable must not be nil"];
    if ([drawable respondsToSelector:@selector(texture)] &&
        ((id<CAMetalDrawable>)drawable).texture.device != (id)self.device)
        [NSException raise:NSInvalidArgumentException format:@"drawable belongs to another device"];
}
- (void)signalDrawable:(id)drawable {
    [self gmCheckDrawable:drawable];
    if ([drawable isKindOfClass:GarnetNativeDrawable.class]) {
        [(GarnetNativeDrawable *)drawable gmPresentAfter:[self gmCommitQueueOperation:nil]];
        return;
    }
    /* QuartzCore attaches an event to the surface and signals it through -signalEvent:value:. */
    if ([drawable respondsToSelector:@selector(signalOnCommandQueue:)])
        [(id<GarnetQueueSyncedDrawable>)drawable signalOnCommandQueue:self];
    /* Its -present does not reliably wait for that event, so the frame has to be finished here. */
    if ([[self gmBackingQueue] gmIsOnRetireQueue]) return;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [[self gmCommitQueueOperation:nil] addCompletedHandler:^(id) { dispatch_semaphore_signal(done); }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC)))
        NSLog(@"GarnetMetal: signalDrawable: earlier work did not finish within 60 s");
}
- (void)waitForDrawable:(id)drawable {
    [self gmCheckDrawable:drawable];
    /* A GarnetNativeDrawable is handed out only once the display has let go of it. */
    if ([drawable respondsToSelector:@selector(waitOnCommandQueue:)])
        [(id<GarnetQueueSyncedDrawable>)drawable waitOnCommandQueue:self];
}
@end
