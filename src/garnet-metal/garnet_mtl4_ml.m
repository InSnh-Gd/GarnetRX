#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#endif

#if __has_include(<Metal/MTL4MachineLearningPipeline.h>) && \
    __has_include(<Metal/MTL4MachineLearningCommandEncoder.h>) && \
    __has_include(<Metal/MTL4ArgumentTable.h>) && \
    __has_include(<Metal/MTL4Compiler.h>)

#import <Metal/MTL4LibraryFunctionDescriptor.h>
#import <Metal/MTLTensor.h>
#include "garnet_mtl4_ml.h"
#include "garnet_mtl4_ml_graph.h"

NS_ASSUME_NONNULL_BEGIN

GARNET_INTERNAL_EXTERN BOOL rdna4_mtl4_commands_available(NSError * _Nullable * _Nullable error);

GARNET_INTERNAL id<MTLLibrary> _Nullable rdna4_mtl4_ml_load_library_url(
    id<MTLDevice> device,
    NSURL *url,
    id<MTLLibrary> _Nullable (^superLoader)(NSError * _Nullable * _Nullable),
    BOOL *handledOut,
    NSError * _Nullable * _Nullable error) API_AVAILABLE(macos(26.0)) {
    return garnet_ml_load_library(device, url, superLoader, handledOut, error);
}

GARNET_INTERNAL id<MTL4MachineLearningPipelineState> _Nullable rdna4_mtl4_ml_pipeline_new(
    id<MTLDevice> device,
    MTL4MachineLearningPipelineDescriptor * _Nullable descriptor,
    NSError * _Nullable * _Nullable error) API_AVAILABLE(macos(26.0)) {
    if (!rdna4_mtl4_commands_available(error)) return nil;
    return garnet_ml_pipeline_new(device, descriptor, error);
}

// ---- RDNA4MTL4MachineLearningCommandEncoder ----

API_AVAILABLE(macos(26.0))
@interface RDNA4MTL4MachineLearningCommandEncoder : NSObject <MTL4MachineLearningCommandEncoder>
@property (nullable, copy, atomic) NSString *label;
@property (nullable, readonly, nonatomic) id<MTL4CommandBuffer> commandBuffer;
- (nullable instancetype)initWithOwner:(id<RDNA4MTL4EncoderOwner>)owner recording:(RDNA4CommandBuffer *)recording;
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
@implementation RDNA4MTL4MachineLearningCommandEncoder {
    __weak id<RDNA4MTL4EncoderOwner> _owner;
    RDNA4CommandBuffer *_recording;
    RDNA4MTL4MachineLearningPipelineState *_pipeline;
    RDNA4MTL4ArgumentTable *_table;
    BOOL _ended;
}

- (nullable instancetype)initWithOwner:(id<RDNA4MTL4EncoderOwner>)owner recording:(RDNA4CommandBuffer *)recording {
    if (!owner || !recording || !(self = [super init])) return nil;
    _owner = owner;
    _recording = recording;
    return self;
}

- (nullable id<MTL4CommandBuffer>)commandBuffer { return _owner; }

- (void)rdna4CheckEncoding {
    if (_ended || !_owner || !_recording)
        [NSException raise:NSInternalInconsistencyException format:@"Metal 4 machine learning encoder has ended"];
}

- (void)pushDebugGroup:(NSString *)string {
    (void)string;
    [self rdna4CheckEncoding];
}

- (void)popDebugGroup {
    [self rdna4CheckEncoding];
}

- (void)insertDebugSignpost:(NSString *)string {
    (void)string;
    [self rdna4CheckEncoding];
}

- (void)barrierAfterEncoderStages:(MTLStages)after beforeEncoderStages:(MTLStages)before
                visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self rdna4CheckEncoding];
    VkPipelineStageFlags2 optional = 0;
    if (RDNA4R.objectShader) optional |= VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT;
    if (RDNA4R.meshShader) optional |= VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT;
    if (RDNA4R.accelStruct) optional |= VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    VkMemoryBarrier2 barrier;
    if (!rdna4mtl4_barrier(after, before, visibility, optional, &barrier))
        [NSException raise:NSInvalidArgumentException format:@"Invalid or unavailable Metal 4 barrier stages"];
    const VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &barrier,
    };
    RDNA4R.cmdPipelineBarrier2([_recording vk], &dependency);
}

- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before
              visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self barrierAfterEncoderStages:after beforeEncoderStages:before visibilityOptions:visibility];
}

- (void)barrierAfterStages:(MTLStages)after beforeQueueStages:(MTLStages)before
         visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self barrierAfterEncoderStages:after beforeEncoderStages:before visibilityOptions:visibility];
}

- (void)updateFence:(id<MTLFence>)fence afterEncoderStages:(MTLStages)stages {
    [self barrierAfterEncoderStages:stages beforeEncoderStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
    [_recording rdna4UpdateFence:fence];
}

- (void)waitForFence:(id<MTLFence>)fence beforeEncoderStages:(MTLStages)stages {
    [self barrierAfterEncoderStages:MTLStageAll beforeEncoderStages:stages visibilityOptions:MTL4VisibilityOptionDevice];
    [_recording rdna4WaitForFence:fence];
}

- (void)setPipelineState:(id<MTL4MachineLearningPipelineState>)pipelineState {
    [self rdna4CheckEncoding];
    if (!pipelineState || ![pipelineState isKindOfClass:RDNA4MTL4MachineLearningPipelineState.class] ||
        pipelineState.device != _recording.device)
        [NSException raise:NSInvalidArgumentException format:@"Incompatible Metal 4 machine learning pipeline state"];
    _pipeline = (RDNA4MTL4MachineLearningPipelineState *)pipelineState;
}

- (void)setArgumentTable:(nullable id<MTL4ArgumentTable>)argumentTable {
    [self rdna4CheckEncoding];
    if (argumentTable && (![argumentTable isKindOfClass:RDNA4MTL4ArgumentTable.class] ||
                          argumentTable.device != _recording.device))
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 argument table belongs to a different device"];
    _table = (RDNA4MTL4ArgumentTable *)argumentTable;
}

- (void)dispatchNetworkWithIntermediatesHeap:(id<MTLHeap>)heap {
    [self rdna4CheckEncoding];
    if (!_pipeline)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 ML dispatch requires a bound pipeline state"];
    if (!_table)
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 ML dispatch requires a bound argument table"];
    if (heap) {
        if (heap.device != _recording.device || heap.size < _pipeline.intermediatesHeapSize)
            [NSException raise:NSInvalidArgumentException format:@"Incompatible or undersized ML intermediates heap"];
    } else if (_pipeline.intermediatesHeapSize > 0u) {
        [NSException raise:NSInvalidArgumentException format:@"Metal 4 ML dispatch requires a non-nil intermediates heap"];
    }

    const uint32_t feedCount = [_pipeline rdna4FeedCount];
    const uint32_t targetCount = [_pipeline rdna4TargetCount];
    const uint32_t total = feedCount + targetCount;
    const garnet_mtl4_ml_tensor_spec_t *specs = [_pipeline rdna4Specs];

    const rdna4mtl4_arguments args = [_table rdna4Snapshot];
    garnet_mtl4_ml_bound_tensor_t bound[GARNET_MTL4_ML_MAX_TENSORS];
    memset(bound, 0, sizeof(bound));
    RDNA4Buffer *backings[GARNET_MTL4_ML_MAX_TENSORS];
    for (uint32_t i = 0u; i < total; ++i) backings[i] = nil;

    for (uint32_t i = 0u; i < total; ++i) {
        rdna4mtl4_binding slot = {0};
        if (!rdna4mtl4_argument_read(&args, RDNA4MTL4_BUFFER_RESOURCE, specs[i].buffer_index, &slot) ||
            slot.kind != RDNA4MTL4_BUFFER_RESOURCE || !slot.value)
            [NSException raise:NSInvalidArgumentException
                        format:@"Metal 4 ML dispatch missing tensor binding at buffer index %u", specs[i].buffer_index];

        RDNA4Buffer *backing = nil;
        garnet_mtl4_ml_tensor_info_t info;
        if (!rdna4_mtl4_lookup_tensor_ml_info(_recording.device, slot.value, &backing, &info) || !backing)
            [NSException raise:NSInvalidArgumentException
                        format:@"Metal 4 ML dispatch invalid or aliasable tensor at buffer index %u", specs[i].buffer_index];

        backings[i] = backing;
        bound[i].backing_id = (uint64_t)(uintptr_t)(__bridge void *)backing;
        bound[i].backing_length = [backing length];
        bound[i].info = info;
    }

    const garnet_mtl4_ml_status_t valSt = garnet_mtl4_ml_validate_dispatch(specs, total, &args, bound);
    if (valSt != GARNET_MTL4_ML_OK) {
        [NSException raise:NSInvalidArgumentException
                    format:@"Metal 4 ML dispatch validation failed: %s", garnet_mtl4_ml_status_str(valSt)];
    }

    // Order prior Metal 4 GPU writes before MPSGraph execution on the same recording VkCommandBuffer.
    rdna4_full_barrier([_recording vk]);

    NSString *message = nil;
    NSArray *live = garnet_ml_encode_network(_pipeline, (id<MTLCommandBuffer>)_recording, bound,
                                             (const id<MTLBuffer> __strong *)(void *)backings, &message);
    if (!live) {
        [_recording rdna4Fail:message];
        [NSException raise:NSInternalInconsistencyException
                    format:@"Metal 4 ML network encoding failed: %@", message];
    }

    // Order MPSGraph writes before subsequent Metal 4 encoders and host readback.
    rdna4_full_barrier([_recording vk]);

    for (id object in live) [_recording rdna4Retain:object];
    if (heap) [_recording rdna4Retain:heap];
}

- (void)endEncoding {
    [self rdna4CheckEncoding];
    _ended = YES;
    [_owner rdna4EncoderEnded:self];
    _recording = nil;
    _pipeline = nil;
    _table = nil;
}
@end
#pragma clang diagnostic pop

GARNET_INTERNAL id<MTL4MachineLearningCommandEncoder> _Nullable rdna4_mtl4_ml_encoder(
    id<RDNA4MTL4EncoderOwner> owner, RDNA4CommandBuffer *recording) API_AVAILABLE(macos(26.0)) {
    return [[RDNA4MTL4MachineLearningCommandEncoder alloc] initWithOwner:owner recording:recording];
}

NS_ASSUME_NONNULL_END
#endif
