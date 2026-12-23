// SPDX-License-Identifier: MIT
#import "gm_native_objc_mtl4_internal.h"
#import "gm_native_objc_render_encoder_internal.h"
#import "gm_native_objc_sync.h"

#import <objc/message.h>

using gm::native::mtl::make_native_objc_error;

namespace {
API_AVAILABLE(macos(26.0))
id function_for_stage(GarnetDevice *device, MTL4FunctionDescriptor *desc, NSError **error) {
    if ([desc isKindOfClass:MTL4LibraryFunctionDescriptor.class]) {
        auto *fd = (MTL4LibraryFunctionDescriptor *)desc;
        if ([fd.library isKindOfClass:GarnetNativeLibrary.class] &&
            (id)fd.library.device == device && fd.name.length) {
            id fn = [fd.library newFunctionWithName:fd.name];
            if (fn) return fn;
        }
    }
    if (error) *error = make_native_objc_error(5, @"expected a render function from a library on this device");
    return nil;
}

API_AVAILABLE(macos(26.0))
bool needs_linking(MTL4StaticLinkingDescriptor *d) {
    return d.functionDescriptors.count || d.privateFunctionDescriptors.count || d.groups.count;
}
} // namespace

@implementation GarnetNativeMTL4Compiler (Render)
- (id)newRenderPipelineStateWithDescriptor:(MTL4RenderPipelineDescriptor *)d
                      compilerTaskOptions:(MTL4CompilerTaskOptions *)options
                                    error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    if (![d isKindOfClass:MTL4RenderPipelineDescriptor.class] || d.colorAttachmentMappingState ||
        !d.rasterizationEnabled || d.maxVertexAmplificationCount > 1 ||
        d.supportVertexBinaryLinking || d.supportFragmentBinaryLinking ||
        d.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled ||
        needs_linking(d.vertexStaticLinkingDescriptor) || needs_linking(d.fragmentStaticLinkingDescriptor) ||
        options.lookupArchives.count) {
        if (error) *error = make_native_objc_error(1, @"unsupported Metal 4 render pipeline descriptor");
        return nil;
    }
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = function_for_stage(self.device, d.vertexFunctionDescriptor, error);
    if (!p.vertexFunction) return nil;
    if (d.fragmentFunctionDescriptor) {
        p.fragmentFunction = function_for_stage(self.device, d.fragmentFunctionDescriptor, error);
        if (!p.fragmentFunction) return nil;
    }
    if (d.label) p.label = d.label;
    p.vertexDescriptor = d.vertexDescriptor;
    p.rasterSampleCount = d.rasterSampleCount ?: 1;
    p.inputPrimitiveTopology = d.inputPrimitiveTopology;
    p.alphaToCoverageEnabled = d.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
    p.alphaToOneEnabled = d.alphaToOneState == MTL4AlphaToOneStateEnabled;
    for (NSUInteger i = 0; i < 8; ++i) {
        auto *src = d.colorAttachments[i];
        if (src.pixelFormat == MTLPixelFormatInvalid) continue;
        auto *dst = p.colorAttachments[i];
        dst.pixelFormat = src.pixelFormat;
        dst.writeMask = src.writeMask;
        dst.blendingEnabled = src.blendingState == MTL4BlendStateEnabled;
        dst.sourceRGBBlendFactor = src.sourceRGBBlendFactor;
        dst.destinationRGBBlendFactor = src.destinationRGBBlendFactor;
        dst.rgbBlendOperation = src.rgbBlendOperation;
        dst.sourceAlphaBlendFactor = src.sourceAlphaBlendFactor;
        dst.destinationAlphaBlendFactor = src.destinationAlphaBlendFactor;
        dst.alphaBlendOperation = src.alphaBlendOperation;
    }
    return [self.device newRenderPipelineStateWithDescriptor:p error:error];
}
@end

/* The parts of the inner encoder that only Metal 4 needs. */
@interface GarnetNativeRenderCommandEncoder (Mtl4Timestamp)
- (void)gmWriteTimestampToGpuVA:(uint64_t)va retaining:(id)object;
/* Implemented by the other parts of the class. */
- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride
                atIndex:(NSUInteger)index;
- (void)executeCommandsInBuffer:(id)commands indirectBuffer:(id)range
           indirectBufferOffset:(NSUInteger)offset;
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after
                  beforeStages:(MTLRenderStages)before;
@end

@implementation GarnetNativeRenderCommandEncoder (Mtl4Timestamp)
- (void)gmWriteTimestampToGpuVA:(uint64_t)va retaining:(id)object {
    if (_ended) return;
    _pools->draws.emplace_back();
    gm::native::render_detail::RecordedDraw &d = _pools->draws.back();
    d.call.kind = gm::native::NativeGfxDrawKind::TimestampSample;
    d.call.timestamp.dst_gpu_va = va;
    d.call.timestamp.with_barrier = true;
    d.call.timestamp.inv_l2 = true;
    [_cmdBuf gmRetainInFlight:object];
}
@end

namespace {
/* Argument table stages, in the order of MTLRenderStage bits that matter here. */
struct StageSetters {
    MTLRenderStages stage;
    SEL buffer, texture, sampler;
};

API_AVAILABLE(macos(26.0))
const StageSetters *stage_setters() {
    static const StageSetters setters[4] = {
        {MTLRenderStageVertex, @selector(setVertexBuffer:offset:atIndex:),
         @selector(setVertexTexture:atIndex:), @selector(setVertexSamplerState:atIndex:)},
        {MTLRenderStageFragment, @selector(setFragmentBuffer:offset:atIndex:),
         @selector(setFragmentTexture:atIndex:), @selector(setFragmentSamplerState:atIndex:)},
        {MTLRenderStageObject, @selector(setObjectBuffer:offset:atIndex:),
         @selector(setObjectTexture:atIndex:), @selector(setObjectSamplerState:atIndex:)},
        {MTLRenderStageMesh, @selector(setMeshBuffer:offset:atIndex:),
         @selector(setMeshTexture:atIndex:), @selector(setMeshSamplerState:atIndex:)},
    };
    return setters;
}

bool forwards_to_encoder(SEL selector) API_AVAILABLE(macos(26.0)) {
    return protocol_getMethodDescription(@protocol(MTL4RenderCommandEncoder), selector, YES, YES).name ||
        protocol_getMethodDescription(@protocol(MTL4RenderCommandEncoder), selector, NO, YES).name;
}
} // namespace

__attribute__((visibility("hidden")))
API_AVAILABLE(macos(26.0))
@interface GarnetNativeMTL4RenderEncoder : NSObject
@property(nonatomic, readonly) GarnetDevice *device;
@property(nonatomic, copy) NSString *label;
@property(nonatomic, readonly) NSUInteger tileWidth, tileHeight;
- (instancetype)initWithOwner:(GarnetNativeMTL4CommandBuffer *)owner
                      command:(GarnetNativeCommandBuffer *)command
                      encoder:(GarnetNativeRenderCommandEncoder *)encoder
                     tileSize:(MTLSize)tileSize;
@end

@implementation GarnetNativeMTL4RenderEncoder {
    GarnetNativeMTL4CommandBuffer *_owner;
    GarnetNativeCommandBuffer *_command;
    GarnetNativeRenderCommandEncoder *_encoder;
    GarnetNativeMTL4ArgumentTable *_tables[4];
    bool _boundStages[4];
    bool _drainAfter;
}

- (instancetype)initWithOwner:(GarnetNativeMTL4CommandBuffer *)owner
                      command:(GarnetNativeCommandBuffer *)command
                      encoder:(GarnetNativeRenderCommandEncoder *)encoder
                     tileSize:(MTLSize)tileSize {
    self = [super init];
    if (self) {
        _owner = owner;
        _command = command;
        _encoder = encoder;
        _device = command.device;
        _tileWidth = tileSize.width;
        _tileHeight = tileSize.height;
    }
    return self;
}

- (void)gmFail:(NSString *)why {
    [_command gmRecordEncodeError:make_native_objc_error(5, why)];
}

- (id)commandBuffer { return _owner; }
/* Debug groups only label captures. */
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)setRenderPipelineState:(id)pipeline {
    if ((![pipeline isKindOfClass:GarnetNativeRenderPipelineState.class] &&
         ![pipeline isKindOfClass:GarnetNativeMeshRenderPipelineState.class]) ||
        [(id<MTLRenderPipelineState>)pipeline device] != (id)_device) {
        [self gmFail:@"invalid Metal 4 render pipeline"];
        return;
    }
    [_encoder setRenderPipelineState:pipeline];
}
- (void)setArgumentTable:(GarnetNativeMTL4ArgumentTable *)table atStages:(MTLRenderStages)stages {
    if ((table && (![table isKindOfClass:GarnetNativeMTL4ArgumentTable.class] || table.device != _device)) ||
        !stages || (stages & ~(MTLRenderStageVertex | MTLRenderStageFragment |
                               MTLRenderStageObject | MTLRenderStageMesh))) {
        [self gmFail:@"invalid render argument table or stages"];
        return;
    }
    for (int i = 0; i < 4; ++i)
        if (stages & stage_setters()[i].stage) _tables[i] = table;
}

// Resolve at draw time. The underlying encoder snapshots resources and
// offsets for each draw, even when the same argument table is rebound.
- (BOOL)gmBindStage:(int)stage {
    GarnetNativeMTL4ArgumentTable *table = _tables[stage];
    if (!table && !_boundStages[stage]) return YES;
    _boundStages[stage] = table != nil;
    const StageSetters &set = stage_setters()[stage];
    const auto *bindings = table ? &[table gmTable] : nullptr;
    using BufferSetter = void (*)(id, SEL, id, NSUInteger, NSUInteger);
    using ObjectSetter = void (*)(id, SEL, id, NSUInteger);
    for (NSUInteger i = 0; i < gm::native::kNativeMtl4MaxBindings; ++i) {
        GarnetNativeBuffer *buffer = nil;
        NSUInteger offset = 0;
        if (bindings && (bindings->bound_mask() & (1u << i))) {
            buffer = [table gmBufferAtIndex:i];
            if (!buffer || buffer.isAliasable || buffer.device != _device) return NO;
            offset = bindings->address_at(i) - buffer.gpuAddress;
            if (offset >= buffer.length) return NO;
        }
        if (stage == 0 && [table gmUsesAttributeStrides])
            [_encoder setVertexBuffer:(id)buffer offset:offset attributeStride:[table gmStrideAtIndex:i] atIndex:i];
        else
            ((BufferSetter)objc_msgSend)(_encoder, set.buffer, buffer, offset, i);
    }
    for (NSUInteger i = 0; i < gm::native::kNativeComputeTexDescLimit; ++i) {
        uint64_t rid = [table gmTextureIDAtIndex:i];
        id texture = rid ? [table gmTextureAtIndex:i] : nil;
        if (rid && !texture) return NO;
        if ([_encoder respondsToSelector:set.texture])
            ((ObjectSetter)objc_msgSend)(_encoder, set.texture, texture, i);
        else if (texture) return NO;
    }
    for (NSUInteger i = 0; i < gm::native::kNativeComputeSampDescLimit; ++i) {
        uint64_t rid = [table gmSamplerIDAtIndex:i];
        id sampler = rid ? [table gmSamplerAtIndex:i] : nil;
        if (rid && !sampler) return NO;
        if ([_encoder respondsToSelector:set.sampler])
            ((ObjectSetter)objc_msgSend)(_encoder, set.sampler, sampler, i);
        else if (sampler) return NO;
    }
    return YES;
}
- (BOOL)gmBindArguments {
    if (!_encoder) return NO;
    for (int i = 0; i < 4; ++i) {
        if (![self gmBindStage:i]) {
            [self gmFail:@"unresolved Metal 4 render argument"];
            return NO;
        }
    }
    return YES;
}

/* ---- Draws ---- */

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base {
    if (![self gmBindArguments]) return;
    [_encoder drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instances baseInstance:base];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instances baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}

- (GarnetNativeBuffer *)gmArgumentsAt:(MTLGPUAddress)address length:(NSUInteger)length
                               offset:(NSUInteger *)offset {
    GarnetNativeBuffer *buffer = gm_mtl4_buffer_for_address(_device, address, length, offset, nullptr);
    if (!buffer || (*offset & 3u)) {
        [self gmFail:@"invalid Metal 4 indirect argument address"];
        return nil;
    }
    return buffer;
}
- (GarnetNativeBuffer *)gmIndicesAt:(MTLGPUAddress)address length:(NSUInteger)length
                               type:(MTLIndexType)type count:(NSUInteger)count
                             offset:(NSUInteger *)offset {
    const NSUInteger element = type == MTLIndexTypeUInt16 ? 2 : 4;
    GarnetNativeBuffer *buffer = gm_mtl4_buffer_for_address(_device, address, length, offset, nullptr);
    if (!buffer || (type != MTLIndexTypeUInt16 && type != MTLIndexTypeUInt32) ||
        (*offset % element) || !length || count > length / element) {
        [self gmFail:@"invalid Metal 4 index range"];
        return nil;
    }
    return buffer;
}

- (void)drawPrimitives:(MTLPrimitiveType)type indirectBuffer:(MTLGPUAddress)address {
    NSUInteger offset = 0;
    GarnetNativeBuffer *args = [self gmArgumentsAt:address
                                            length:sizeof(MTLDrawPrimitivesIndirectArguments)
                                            offset:&offset];
    if (args && [self gmBindArguments])
        [_encoder drawPrimitives:type indirectBuffer:(id)args indirectBufferOffset:offset];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType indexBuffer:(MTLGPUAddress)address
            indexBufferLength:(NSUInteger)length instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance {
    NSUInteger offset = 0;
    GarnetNativeBuffer *indices = [self gmIndicesAt:address length:length type:indexType
                                              count:count offset:&offset];
    if (indices && [self gmBindArguments])
        [_encoder drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:(id)indices
                      indexBufferOffset:offset instanceCount:instances baseVertex:baseVertex
                           baseInstance:baseInstance];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType indexBuffer:(MTLGPUAddress)address
            indexBufferLength:(NSUInteger)length instanceCount:(NSUInteger)instances {
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:address
              indexBufferLength:length instanceCount:instances baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType indexBuffer:(MTLGPUAddress)address
            indexBufferLength:(NSUInteger)length {
    [self drawIndexedPrimitives:type indexCount:count indexType:indexType indexBuffer:address
              indexBufferLength:length instanceCount:1];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexType:(MTLIndexType)indexType
                  indexBuffer:(MTLGPUAddress)address indexBufferLength:(NSUInteger)length
               indirectBuffer:(MTLGPUAddress)indirectAddress {
    NSUInteger indexOffset = 0, argumentOffset = 0;
    GarnetNativeBuffer *indices = [self gmIndicesAt:address length:length type:indexType
                                              count:0 offset:&indexOffset];
    if (!indices) return;
    GarnetNativeBuffer *args = [self gmArgumentsAt:indirectAddress
                                            length:sizeof(MTLDrawIndexedPrimitivesIndirectArguments)
                                            offset:&argumentOffset];
    if (args && [self gmBindArguments])
        [_encoder drawIndexedPrimitives:type indexType:indexType indexBuffer:(id)indices
                      indexBufferOffset:indexOffset indirectBuffer:(id)args
                   indirectBufferOffset:argumentOffset];
}

- (void)drawMeshThreadgroupsWithIndirectBuffer:(MTLGPUAddress)address
                   threadsPerObjectThreadgroup:(MTLSize)object
                     threadsPerMeshThreadgroup:(MTLSize)mesh {
    NSUInteger offset = 0;
    GarnetNativeBuffer *args = [self gmArgumentsAt:address
                                            length:sizeof(MTLDispatchThreadgroupsIndirectArguments)
                                            offset:&offset];
    if (args && [self gmBindArguments])
        [_encoder drawMeshThreadgroupsWithIndirectBuffer:(id)args indirectBufferOffset:offset
                             threadsPerObjectThreadgroup:object threadsPerMeshThreadgroup:mesh];
}

- (void)executeCommandsInBuffer:(id)commands indirectBuffer:(MTLGPUAddress)address {
    NSUInteger offset = 0;
    GarnetNativeBuffer *range = [self gmArgumentsAt:address
                                             length:sizeof(MTLIndirectCommandBufferExecutionRange)
                                             offset:&offset];
    if (range && [self gmBindArguments])
        [_encoder executeCommandsInBuffer:commands indirectBuffer:(id)range indirectBufferOffset:offset];
}

/* The render pipeline cannot be built with a color attachment map. */
- (void)setColorAttachmentMap:(id)map {
    if (map) [self gmFail:@"color attachment remapping is not supported"];
}

- (void)writeTimestampWithGranularity:(NSInteger)granularity afterStage:(MTLRenderStages)stage
                             intoHeap:(id)counterHeap atIndex:(NSUInteger)index {
    (void)granularity;
    auto *heap = static_cast<GarnetNativeMTL4CounterHeap *>(counterHeap);
    if (!stage || ![heap isKindOfClass:GarnetNativeMTL4CounterHeap.class] || heap.device != _device ||
        ![heap gmSlotGpuVA:index]) {
        [self gmFail:@"invalid render timestamp stage, counter heap or index"];
        return;
    }
    [_encoder gmWriteTimestampToGpuVA:[heap gmSlotGpuVA:index] retaining:heap];
}

/* ---- Barriers and fences ---- */

/* Work of earlier encoders is drained before the pass; inside the pass the inner
 * encoder flushes between the draws on either side. */
- (void)gmBarrierAfter:(NSUInteger)after before:(NSUInteger)before
            visibility:(NSUInteger)visibility {
    if (!gm_mtl4_valid_barrier(after, before, visibility)) {
        [self gmFail:@"invalid Metal 4 barrier stages"];
        return;
    }
    [_encoder memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures
                         afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageVertex];
}
- (void)barrierAfterEncoderStages:(NSUInteger)after beforeEncoderStages:(NSUInteger)before
                visibilityOptions:(NSUInteger)visibility {
    [self gmBarrierAfter:after before:before visibility:visibility];
}
- (void)barrierAfterQueueStages:(NSUInteger)after beforeStages:(NSUInteger)before
              visibilityOptions:(NSUInteger)visibility {
    [self gmBarrierAfter:after before:before visibility:visibility];
    [_command gmAppendExternalBatch:^NSError * { return nil; }];
}
- (void)barrierAfterStages:(NSUInteger)after beforeQueueStages:(NSUInteger)before
         visibilityOptions:(NSUInteger)visibility {
    [self gmBarrierAfter:after before:before visibility:visibility];
    _drainAfter = true;
}

- (BOOL)gmCheckFence:(id)fence stages:(NSUInteger)stages {
    if ([fence isKindOfClass:GarnetNativeFence.class] && [(GarnetNativeFence *)fence device] == _device &&
        stages && (stages == MTLStageAll || !(stages & ~(MTLStageVertex | MTLStageFragment |
                                                        MTLStageObject | MTLStageMesh)))) return YES;
    [self gmFail:@"invalid Metal 4 render fence or scope"];
    return NO;
}
- (void)updateFence:(id)fence afterEncoderStages:(NSUInteger)stages {
    if ([self gmCheckFence:fence stages:stages]) [_encoder updateFence:fence afterStages:(MTLRenderStages)stages];
}
- (void)waitForFence:(id)fence beforeEncoderStages:(NSUInteger)stages {
    if ([self gmCheckFence:fence stages:stages]) [_encoder waitForFence:fence beforeStages:(MTLRenderStages)stages];
}

/* ---- Everything else shares its signature with the Metal 3 encoder ---- */

- (BOOL)respondsToSelector:(SEL)selector {
    return [super respondsToSelector:selector] ||
        (forwards_to_encoder(selector) && [GarnetNativeRenderCommandEncoder instancesRespondToSelector:selector]);
}
- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector {
    NSMethodSignature *signature = [super methodSignatureForSelector:selector];
    if (!signature && forwards_to_encoder(selector))
        signature = [GarnetNativeRenderCommandEncoder instanceMethodSignatureForSelector:selector];
    return signature;
}
- (void)forwardInvocation:(NSInvocation *)invocation {
    const SEL selector = invocation.selector;
    if (!forwards_to_encoder(selector) || ![_encoder respondsToSelector:selector]) {
        [self doesNotRecognizeSelector:selector];
        return;
    }
    const char *name = sel_getName(selector);
    if ((!strncmp(name, "draw", 4) || !strncmp(name, "executeCommands", 15) ||
         !strncmp(name, "dispatchThreadsPerTile", 22)) && ![self gmBindArguments])
        return;
    [invocation invokeWithTarget:_encoder];
}

- (void)endEncoding {
    [_encoder endEncoding];
    if (_drainAfter) [_command gmAppendExternalBatch:^NSError * { return nil; }];
    _encoder = nil;
    _command = nil;
    _owner = nil;
}
@end

@implementation GarnetNativeMTL4CommandBuffer (Render)
- (id)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)d
                                 options:(NSUInteger)options API_AVAILABLE(macos(26.0)) {
    if (![d isKindOfClass:MTL4RenderPassDescriptor.class] || options ||
        d.imageblockSampleLength || d.threadgroupMemoryLength ||
        d.rasterizationRateMap || d.supportColorAttachmentMapping)
        return nil;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    for (NSUInteger i = 0; i < 8; ++i) {
        auto *a = d.colorAttachments[i];
        if (!a.texture) continue;
        if ((id)a.texture.device != self.device || (a.resolveTexture && (id)a.resolveTexture.device != self.device)) return nil;
        pass.colorAttachments[i] = a;
    }
    if (d.depthAttachment.texture) {
        if ((id)d.depthAttachment.texture.device != self.device) return nil;
        pass.depthAttachment = d.depthAttachment;
    }
    if (d.stencilAttachment.texture) {
        if ((id)d.stencilAttachment.texture.device != self.device) return nil;
        pass.stencilAttachment = d.stencilAttachment;
    }
    pass.visibilityResultBuffer = d.visibilityResultBuffer;
    pass.visibilityResultType = d.visibilityResultType;
    pass.renderTargetArrayLength = d.renderTargetArrayLength;
    pass.renderTargetWidth = d.renderTargetWidth;
    pass.renderTargetHeight = d.renderTargetHeight;
    pass.defaultRasterSampleCount = d.defaultRasterSampleCount;
    MTLSamplePosition positions[8];
    const NSUInteger samples = [d getSamplePositions:nullptr count:0];
    if (samples > 8) return nil;
    if (samples) {
        [d getSamplePositions:positions count:samples];
        [pass setSamplePositions:positions count:samples];
    }
    GarnetNativeCommandBuffer *cb = [self gmRecordingBuffer];
    GarnetNativeRenderCommandEncoder *encoder = [cb renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return nil;
    return [[GarnetNativeMTL4RenderEncoder alloc] initWithOwner:self command:cb encoder:encoder
                                                       tileSize:MTLSizeMake(d.tileWidth, d.tileHeight, 0)];
}
- (id)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)d API_AVAILABLE(macos(26.0)) {
    return [self renderCommandEncoderWithDescriptor:d options:0];
}
@end
