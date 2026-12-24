/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mtl4_ml.m - See gm_native_mtl4_ml.h.
 *
 * Plain Objective-C because it shares ../garnet_mtl4_ml_graph.h with the other backend. The native
 * command buffer is a complete MTLCommandBuffer, so the system graph framework encodes into it.
 */
#import "gm_native_mtl4_ml.h"

#include "../garnet_mtl4_ml_graph.h"

NS_ASSUME_NONNULL_BEGIN

/* The parts of the native Objective-C++ classes used here. */
@interface GarnetNativeTensor : NSObject
@property (nonatomic, readonly) id<MTLBuffer> gmBacking;
@property (nonatomic, readonly) NSUInteger offset;
@property (nonatomic, readonly) NSInteger dataType;
@property (nonatomic, readonly) NSUInteger rank;
- (NSUInteger)gmExtentAtDimension:(NSUInteger)dim;
- (NSUInteger)gmStrideElementsAtDimension:(NSUInteger)dim;
@end

@interface GarnetNativeMTL4ArgumentTable : NSObject
@property (nonatomic, readonly, nullable, weak) id<MTLDevice> device;
- (nullable GarnetNativeTensor *)gmTensorAtIndex:(NSUInteger)index;
@end

@interface GarnetNativeCommandBuffer : NSObject
- (void)gmRecordEncodeError:(NSError *)error;
- (void)gmRetainInFlight:(id)object;
- (void)gmAppendExternalBatch:(NSError * _Nullable (^)(void))block;
@end

@interface GarnetNativeMTL4CommandBuffer : NSObject
@property (nonatomic, readonly, nullable, weak) id<MTLDevice> device;
- (nullable GarnetNativeCommandBuffer *)gmRecordingBuffer;
@end

BOOL gm_mtl4_valid_barrier(NSUInteger after, NSUInteger before, NSUInteger visibility);

id _Nullable gm_native_ml_library(id<MTLDevice> device, NSURL *url,
                                  id _Nullable (^systemLoader)(NSError * _Nullable * _Nullable),
                                  BOOL *handled, NSError * _Nullable * _Nullable error) {
    return garnet_ml_load_library(device, url, systemLoader, handled, error);
}

id _Nullable gm_native_ml_pipeline(id<MTLDevice> device, id _Nullable descriptor,
                                   NSError * _Nullable * _Nullable error) {
    return garnet_ml_pipeline_new(device, descriptor, error);
}

API_AVAILABLE(macos(26.0))
__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4MachineLearningEncoder : NSObject <MTL4MachineLearningCommandEncoder>
@property (nullable, copy, atomic) NSString *label;
@property (nullable, readonly, nonatomic) id<MTL4CommandBuffer> commandBuffer;
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
@implementation GarnetNativeMTL4MachineLearningEncoder {
    __weak GarnetNativeMTL4CommandBuffer *_owner;
    GarnetNativeCommandBuffer *_recording;
    id<MTLDevice> _device;
    RDNA4MTL4MachineLearningPipelineState *_pipeline;
    GarnetNativeMTL4ArgumentTable *_table;
}

- (instancetype)initWithOwner:(GarnetNativeMTL4CommandBuffer *)owner recording:(GarnetNativeCommandBuffer *)recording {
    if (!(self = [super init])) return nil;
    _owner = owner;
    _recording = recording;
    _device = owner.device;
    return self;
}

- (nullable id<MTL4CommandBuffer>)commandBuffer { return (id<MTL4CommandBuffer>)_owner; }

- (void)gmCheckEncoding {
    if (!_recording)
        [NSException raise:NSInternalInconsistencyException format:@"Metal 4 machine learning encoder has ended"];
}

- (void)pushDebugGroup:(NSString *)string {
    (void)string;
    [self gmCheckEncoding];
}
- (void)popDebugGroup { [self gmCheckEncoding]; }
- (void)insertDebugSignpost:(NSString *)string {
    (void)string;
    [self gmCheckEncoding];
}

/* External batches drain every kind of earlier GPU work before the next batch starts. */
- (void)gmOrder {
    [_recording gmAppendExternalBatch:^NSError * _Nullable { return nil; }];
}

- (void)barrierAfterEncoderStages:(MTLStages)after beforeEncoderStages:(MTLStages)before
                visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self gmCheckEncoding];
    if (!gm_mtl4_valid_barrier(after, before, visibility))
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 barrier stages"];
    [self gmOrder];
}
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before
              visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self barrierAfterEncoderStages:after beforeEncoderStages:before visibilityOptions:visibility];
}
- (void)barrierAfterStages:(MTLStages)after beforeQueueStages:(MTLStages)before
         visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self barrierAfterEncoderStages:after beforeEncoderStages:before visibilityOptions:visibility];
}

- (void)gmFence:(id<MTLFence>)fence stages:(MTLStages)stages update:(BOOL)update {
    [self gmCheckEncoding];
    if (!fence || fence.device != _device || !gm_mtl4_valid_barrier(stages, stages, 0))
        [NSException raise:NSInvalidArgumentException format:@"Invalid Metal 4 fence or stages"];
    id<MTLBlitCommandEncoder> blit = [(id<MTLCommandBuffer>)_recording blitCommandEncoder];
    if (update) [blit updateFence:fence];
    else [blit waitForFence:fence];
    [blit endEncoding];
}
- (void)updateFence:(id<MTLFence>)fence afterEncoderStages:(MTLStages)stages {
    [self gmFence:fence stages:stages update:YES];
}
- (void)waitForFence:(id<MTLFence>)fence beforeEncoderStages:(MTLStages)stages {
    [self gmFence:fence stages:stages update:NO];
}

- (void)setPipelineState:(id<MTL4MachineLearningPipelineState>)pipelineState {
    [self gmCheckEncoding];
    if (![(id)pipelineState isKindOfClass:RDNA4MTL4MachineLearningPipelineState.class] ||
        pipelineState.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"Incompatible Metal 4 machine learning pipeline state"];
    _pipeline = (RDNA4MTL4MachineLearningPipelineState *)pipelineState;
}

- (void)setArgumentTable:(nullable id<MTL4ArgumentTable>)argumentTable {
    [self gmCheckEncoding];
    if (argumentTable && (![(id)argumentTable isKindOfClass:GarnetNativeMTL4ArgumentTable.class] ||
                          argumentTable.device != _device))
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 argument table belongs to a different device"];
    _table = (GarnetNativeMTL4ArgumentTable *)argumentTable;
}

/* False for a tensor whose elements do not fill whole bytes; networks take none of those. */
static BOOL gm_ml_bound_tensor(GarnetNativeTensor *tensor, garnet_mtl4_ml_bound_tensor_t *out) {
    unsigned bytes = 0;
    if (tensor.rank > RDNA4_TENSOR_MAX_RANK ||
        !garnet_mtl4_ml_mtl_to_mps_dtype((uint32_t)tensor.dataType, &(uint32_t){0}, &bytes) || !bytes)
        return NO;
    memset(out, 0, sizeof *out);
    out->backing_id = (uint64_t)(uintptr_t)(__bridge void *)tensor.gmBacking;
    out->backing_length = tensor.gmBacking.length;
    out->info.rank = (uint32_t)tensor.rank;
    out->info.mtl_data_type = (uint32_t)tensor.dataType;
    out->info.buffer_offset = tensor.offset;
    out->info.layout.alignment = bytes;
    out->info.layout.element_bits = bytes * 8u;
    uint64_t last = 0;
    for (uint32_t d = 0; d < out->info.rank; ++d) {
        out->info.extents[d] = (int64_t)[tensor gmExtentAtDimension:d];
        out->info.layout.byte_strides[d] = (uint64_t)[tensor gmStrideElementsAtDimension:d] * bytes;
        if (out->info.extents[d] <= 0) return NO;
        last += (uint64_t)(out->info.extents[d] - 1) * out->info.layout.byte_strides[d];
    }
    out->info.layout.bytes = last + bytes;
    return YES;
}

- (void)dispatchNetworkWithIntermediatesHeap:(id<MTLHeap>)heap {
    [self gmCheckEncoding];
    if (!_pipeline || !_table)
        [NSException raise:NSInvalidArgumentException
                    format:@"Metal 4 ML dispatch requires a pipeline state and an argument table"];
    if (heap ? heap.device != _device || heap.size < _pipeline.intermediatesHeapSize
             : _pipeline.intermediatesHeapSize > 0u)
        [NSException raise:NSInvalidArgumentException format:@"Incompatible or undersized ML intermediates heap"];

    const uint32_t total = [_pipeline rdna4FeedCount] + [_pipeline rdna4TargetCount];
    const garnet_mtl4_ml_tensor_spec_t *specs = [_pipeline rdna4Specs];
    garnet_mtl4_ml_bound_tensor_t bound[GARNET_MTL4_ML_MAX_TENSORS];
    id<MTLBuffer> backings[GARNET_MTL4_ML_MAX_TENSORS];
    rdna4mtl4_arguments args;
    (void)rdna4mtl4_arguments_init(&args, RDNA4MTL4_MAX_BUFFERS, 0, 0, true, false);
    for (uint32_t i = 0u; i < total; ++i) {
        GarnetNativeTensor *tensor = [_table gmTensorAtIndex:specs[i].buffer_index];
        if (!tensor)
            [NSException raise:NSInvalidArgumentException
                        format:@"Metal 4 ML dispatch missing tensor binding at buffer index %u", specs[i].buffer_index];
        if (tensor.gmBacking.isAliasable || !gm_ml_bound_tensor(tensor, &bound[i]))
            [NSException raise:NSInvalidArgumentException
                        format:@"Metal 4 ML dispatch invalid or aliasable tensor at buffer index %u", specs[i].buffer_index];
        backings[i] = tensor.gmBacking;
        (void)rdna4mtl4_argument_write(&args, specs[i].buffer_index,
            (rdna4mtl4_binding){.kind = RDNA4MTL4_BUFFER_RESOURCE, .value = bound[i].backing_id});
    }
    const garnet_mtl4_ml_status_t status = garnet_mtl4_ml_validate_dispatch(specs, total, &args, bound);
    if (status != GARNET_MTL4_ML_OK)
        [NSException raise:NSInvalidArgumentException
                    format:@"Metal 4 ML dispatch validation failed: %s", garnet_mtl4_ml_status_str(status)];

    [self gmOrder];
    NSString *message = nil;
    NSArray *live = garnet_ml_encode_network(_pipeline, (id<MTLCommandBuffer>)_recording, bound, backings, &message);
    if (!live) {
        [_recording gmRecordEncodeError:garnet_ml_nserror(message ?: @"network encoding failed")];
        return;
    }
    [self gmOrder];
    [_recording gmRetainInFlight:live];
    if (heap) [_recording gmRetainInFlight:heap];
}

- (void)endEncoding {
    [self gmCheckEncoding];
    _recording = nil;
    _pipeline = nil;
    _table = nil;
}
@end

@interface GarnetNativeMTL4CommandBuffer (MachineLearning)
@end

@implementation GarnetNativeMTL4CommandBuffer (MachineLearning)
- (nullable id<MTL4MachineLearningCommandEncoder>)machineLearningCommandEncoder API_AVAILABLE(macos(26.0)) {
    GarnetNativeCommandBuffer *recording = [self gmRecordingBuffer];
    return recording ? [[GarnetNativeMTL4MachineLearningEncoder alloc] initWithOwner:self recording:recording] : nil;
}
@end
#pragma clang diagnostic pop

NS_ASSUME_NONNULL_END
