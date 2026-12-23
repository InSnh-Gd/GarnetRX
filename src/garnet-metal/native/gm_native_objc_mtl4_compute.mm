// SPDX-License-Identifier: MIT
// Metal 4 compute encoder, command buffer and queue commands.
#import "gm_native_objc_mtl4_internal.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_drawable.h"
#import "gm_native_objc_sync.h"

#import <objc/runtime.h>

using gm::native::mtl::make_native_objc_error;

namespace gm::native::mtl {
NSError *resolve_indirect_thread_dispatches(std::vector<ComputeDispatchItem> &dispatches) {
    for (auto it = dispatches.begin(); it != dispatches.end();) {
        ComputeDispatchItem &item = *it;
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
            std::memcpy(item.imageTableCpu + GM_NATIVE_STAGE_TABLE_GRID_SIZE_BASE, item.grid,
                        sizeof(item.grid));
        }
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
    if (!owner || owner.device != device || owner.isAliasable ||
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
    /* MTLStages bits: vertex..mesh, resource state, dispatch, blit, acceleration, ML. */
    constexpr NSUInteger known = 0x1full | (0x1full << 26);
    auto stages = [](NSUInteger s) {
        return s && (s == static_cast<NSUInteger>(INT64_MAX) || !(s & ~known));
    };
    return stages(after) && stages(before) && !(visibility & ~NSUInteger(3));
}

namespace {
bool is_blit_selector(SEL selector) {
    const char *name = sel_getName(selector);
    return !strncmp(name, "copyFrom", 8) || !strncmp(name, "copyIndirectCommandBuffer", 25) ||
        !strncmp(name, "optimize", 8) || !strncmp(name, "generateMipmaps", 15) ||
        !strncmp(name, "resetCommandsInBuffer", 21);
}

/* Timestamps are kept as raw GPU ticks, the unit of queryTimestampFrequency. */
NSError *write_timestamp(GarnetNativeMTL4CounterHeap *heap, uint64_t va) {
    auto core = [heap gmCore];
    if (!core) return make_native_objc_error(1, @"timestamp device core unavailable");
    uint64_t seq = 0;
    std::string err;
    std::lock_guard<std::mutex> lock(core->runnerMutex);
    if (!core->runner || !core->runner->is_initialized())
        return make_native_objc_error(1, @"GPU timestamp counter unavailable");
    const auto res = core->runner->submit_timestamp_write_async(va, /*inv_l2=*/true, 5000000000ull, seq);
    if (!res.ok || !seq || !core->runner->wait_seqno(seq, 5000000000ull, err))
        return make_native_objc_error(4, [NSString stringWithFormat:@"GPU timestamp failed: %s",
                                          res.ok ? err.c_str() : res.error.c_str()]);
    return nil;
}

bool append_timestamp(GarnetNativeCommandBuffer *cb, GarnetDevice *device, id heapObject,
                      NSUInteger index) {
    auto *heap = static_cast<GarnetNativeMTL4CounterHeap *>(heapObject);
    if (![heap isKindOfClass:GarnetNativeMTL4CounterHeap.class] || heap.device != device ||
        index >= heap.count || ![heap gmSlotGpuVA:index]) {
        [cb gmRecordEncodeError:make_native_objc_error(5, @"invalid counter heap or index")];
        return false;
    }
    const uint64_t va = [heap gmSlotGpuVA:index];
    [cb gmAppendExternalBatch:^NSError * { return write_timestamp(heap, va); }];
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

/* The threadgroup size is part of the arguments, and the hardware only takes group
 * counts indirectly. Copy the arguments once earlier GPU work has produced them and
 * let the command buffer read them when it submits the dispatch. */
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
    GarnetNativeBuffer *staging = (GarnetNativeBuffer *)[(id<MTLDevice>)self.device
        newBufferWithLength:sizeof(MTLDispatchThreadsIndirectArguments) options:MTLResourceStorageModeShared];
    GarnetNativeBlitCommandEncoder *blit = staging ? [self gmBeginBlit] : nil;
    if (!blit) {
        [_innerCB gmRecordEncodeError:make_native_objc_error(2, @"indirect argument staging failed")];
        return;
    }
    [blit copyFromBuffer:args sourceOffset:offset toBuffer:staging destinationOffset:0
                    size:sizeof(MTLDispatchThreadsIndirectArguments)];
    [blit endEncoding];
    [_innerCB gmAppendExternalBatch:^NSError * { return nil; }];
    if ([self gmBindComputePipeline]) [_innerCompute gmDispatchThreadsIndirect:staging];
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

- (void)gmBarrierAfter:(NSUInteger)after before:(NSUInteger)before
            visibility:(NSUInteger)visibility queue:(BOOL)queue {
    if (_ended) return;
    if (!gm_mtl4_valid_barrier(after, before, visibility)) {
        [_innerCB gmRecordEncodeError:make_native_objc_error(5, @"invalid Metal 4 barrier stages")];
        return;
    }
    if (!queue && !((after | before) & ~NSUInteger(MTLStageDispatch))) {
        [_innerCB gmAppendComputeBarrier];
        return;
    }
    /* External batches drain compute, copy and graphics work before the next batch. */
    [_innerCB gmAppendExternalBatch:^NSError * {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return nil;
    }];
}

- (void)barrierAfterEncoderStages:(NSUInteger)after beforeEncoderStages:(NSUInteger)before
                visibilityOptions:(NSUInteger)visibility {
    [self gmBarrierAfter:after before:before visibility:visibility queue:NO];
}
- (void)barrierAfterQueueStages:(NSUInteger)after beforeStages:(NSUInteger)before
              visibilityOptions:(NSUInteger)visibility {
    [self gmBarrierAfter:after before:before visibility:visibility queue:YES];
}
- (void)barrierAfterStages:(NSUInteger)after beforeQueueStages:(NSUInteger)before
         visibilityOptions:(NSUInteger)visibility {
    [self gmBarrierAfter:after before:before visibility:visibility queue:YES];
}

/* ---- Blit commands without a method of their own ---- */

- (BOOL)respondsToSelector:(SEL)selector {
    return class_respondsToSelector(object_getClass(self), selector) ||
        (is_blit_selector(selector) && [GarnetNativeBlitCommandEncoder instancesRespondToSelector:selector]);
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector {
    NSMethodSignature *signature = [super methodSignatureForSelector:selector];
    if (!signature && is_blit_selector(selector))
        signature = [GarnetNativeBlitCommandEncoder instanceMethodSignatureForSelector:selector];
    return signature;
}

- (void)forwardInvocation:(NSInvocation *)invocation {
    if (!is_blit_selector(invocation.selector) ||
        ![GarnetNativeBlitCommandEncoder instancesRespondToSelector:invocation.selector]) {
        [self doesNotRecognizeSelector:invocation.selector];
        return;
    }
    GarnetNativeBlitCommandEncoder *blit = [self gmBeginBlit];
    if (!blit) return;
    [invocation invokeWithTarget:blit];
    [blit endEncoding];
}

/* ---- Acceleration structures ---- */

- (nullable GarnetNativeAccelerationStructureCommandEncoder *)gmBeginAcceleration {
    if (_ended) return nil;
    [_innerCompute endEncoding];
    _innerCompute = nil;
    return [_innerCB accelerationStructureCommandEncoder];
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
        range.location > heap.count || range.length > heap.count - range.location || !buffer ||
        (offset & 7u) || range.length * sizeof(uint64_t) > available) {
        [cb gmRecordEncodeError:make_native_objc_error(5, @"invalid counter heap resolve range")];
        return;
    }
    if (!range.length) return;
    GarnetNativeBlitCommandEncoder *blit = [cb blitCommandEncoder];
    if (waitFence) [blit waitForFence:waitFence];
    [blit copyFromBuffer:[heap gmBuffer] sourceOffset:range.location * sizeof(uint64_t)
                toBuffer:buffer destinationOffset:offset size:range.length * sizeof(uint64_t)];
    if (updateFence) [blit updateFence:updateFence];
    [blit endEncoding];
}
@end

@implementation GarnetNativeMTL4CommandQueue (Presentation)

/* commit:count: returns only after the GPU finished, so a drawable is already safe to
 * present after signalDrawable: and there is nothing to wait for before rendering. */
- (void)gmCheckDrawable:(id)drawable {
    if (![drawable isKindOfClass:GarnetNativeDrawable.class] ||
        ((GarnetNativeDrawable *)drawable).texture.device != self.device)
        [NSException raise:NSInvalidArgumentException format:@"drawable belongs to another device"];
}
- (void)signalDrawable:(id)drawable { [self gmCheckDrawable:drawable]; }
- (void)waitForDrawable:(id)drawable { [self gmCheckDrawable:drawable]; }

/* The device creates no sparse buffers and its sparse heap cannot alias pages between
 * textures, so these cannot be carried out. */
- (void)updateBufferMappings:(id)buffer heap:(nullable id)heap
                  operations:(const void *)operations count:(NSUInteger)count {
    (void)buffer; (void)heap; (void)operations;
    if (count) [NSException raise:NSInvalidArgumentException format:@"sparse buffers are not supported"];
}
- (void)copyBufferMappingsFromBuffer:(id)source toBuffer:(id)destination
                          operations:(const void *)operations count:(NSUInteger)count {
    (void)source; (void)destination; (void)operations;
    if (count) [NSException raise:NSInvalidArgumentException format:@"sparse buffers are not supported"];
}
- (void)copyTextureMappingsFromTexture:(id)source toTexture:(id)destination
                            operations:(const void *)operations count:(NSUInteger)count {
    (void)source; (void)destination; (void)operations;
    if (count) [NSException raise:NSInvalidArgumentException
                           format:@"copying sparse texture mappings is not supported"];
}
@end
