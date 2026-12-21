// SPDX-License-Identifier: MIT
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_sync.h"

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

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4RenderEncoder : NSObject
@property(nonatomic, readonly) GarnetDevice *device;
@property(nonatomic, copy) NSString *label;
- (instancetype)initWithCommand:(GarnetNativeCommandBuffer *)command
                         encoder:(GarnetNativeRenderCommandEncoder *)encoder;
@end

@implementation GarnetNativeMTL4RenderEncoder {
    GarnetNativeCommandBuffer *_command;
    GarnetNativeRenderCommandEncoder *_encoder;
    GarnetNativeMTL4ArgumentTable *_vertex;
    GarnetNativeMTL4ArgumentTable *_fragment;
}

- (instancetype)initWithCommand:(GarnetNativeCommandBuffer *)command
                         encoder:(GarnetNativeRenderCommandEncoder *)encoder {
    self = [super init];
    if (self) {
        _command = command;
        _encoder = encoder;
        _device = command.device;
    }
    return self;
}

- (void)setRenderPipelineState:(id)pipeline {
    if (![pipeline isKindOfClass:GarnetNativeRenderPipelineState.class] ||
        [(GarnetNativeRenderPipelineState *)pipeline device] != _device) {
        [_command gmRecordEncodeError:make_native_objc_error(5, @"invalid Metal 4 render pipeline")];
        return;
    }
    [_encoder setRenderPipelineState:pipeline];
}
- (void)setViewport:(MTLViewport)viewport { [_encoder setViewport:viewport]; }
- (void)setScissorRect:(MTLScissorRect)rect { [_encoder setScissorRect:rect]; }
- (void)setCullMode:(MTLCullMode)mode { [_encoder setCullMode:mode]; }
- (void)setFrontFacingWinding:(MTLWinding)winding { [_encoder setFrontFacingWinding:winding]; }
- (void)setArgumentTable:(GarnetNativeMTL4ArgumentTable *)table atStages:(MTLRenderStages)stages {
    if ((table && (![table isKindOfClass:GarnetNativeMTL4ArgumentTable.class] || table.device != _device)) ||
        !stages || (stages & ~(MTLRenderStageVertex | MTLRenderStageFragment))) {
        [_command gmRecordEncodeError:make_native_objc_error(5, @"invalid render argument table or stages")];
        return;
    }
    if (stages & MTLRenderStageVertex) _vertex = table;
    if (stages & MTLRenderStageFragment) _fragment = table;
}

// Resolve at draw time. The underlying encoder snapshots resources and
// offsets for each draw, even when the same argument table is rebound.
- (BOOL)gmBind:(GarnetNativeMTL4ArgumentTable *)table vertex:(BOOL)vertex {
    const auto *bindings = table ? &[table gmTable] : nullptr;
    for (NSUInteger i = 0; i < gm::native::kNativeMtl4MaxBindings; ++i) {
        GarnetNativeBuffer *buffer = nil;
        NSUInteger offset = 0;
        if (bindings && (bindings->bound_mask() & (1u << i))) {
            buffer = [table gmBufferAtIndex:i];
            if (!buffer || buffer.isAliasable || buffer.device != _device) return NO;
            offset = bindings->address_at(i) - buffer.gpuAddress;
            if (offset >= buffer.length) return NO;
        }
        if (vertex) [_encoder setVertexBuffer:buffer offset:offset atIndex:i];
        else [_encoder setFragmentBuffer:buffer offset:offset atIndex:i];
    }
    for (NSUInteger i = 0; i < gm::native::kNativeComputeTexDescLimit; ++i) {
        uint64_t rid = [table gmTextureIDAtIndex:i];
        id texture = rid ? [table gmTextureAtIndex:i] : nil;
        if (rid && !texture) return NO;
        if (vertex) [_encoder setVertexTexture:texture atIndex:i];
        else [_encoder setFragmentTexture:texture atIndex:i];
    }
    for (NSUInteger i = 0; i < gm::native::kNativeComputeSampDescLimit; ++i) {
        uint64_t rid = [table gmSamplerIDAtIndex:i];
        id sampler = rid ? [table gmSamplerAtIndex:i] : nil;
        if (rid && !sampler) return NO;
        if (vertex) [_encoder setVertexSamplerState:sampler atIndex:i];
        else [_encoder setFragmentSamplerState:sampler atIndex:i];
    }
    return YES;
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base {
    if (!_encoder) return;
    if (![self gmBind:_vertex vertex:YES] || ![self gmBind:_fragment vertex:NO]) {
        [_command gmRecordEncodeError:make_native_objc_error(5, @"unresolved Metal 4 render argument")];
        return;
    }
    [_encoder drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instances baseInstance:base];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instances baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}
- (BOOL)gmCheckFence:(id)fence stages:(NSUInteger)stages {
    if ([fence isKindOfClass:GarnetNativeFence.class] && [(GarnetNativeFence *)fence device] == _device &&
        stages && (stages == MTLStageAll || !(stages & ~(MTLStageVertex | MTLStageFragment)))) return YES;
    [_command gmRecordEncodeError:make_native_objc_error(5, @"invalid Metal 4 render fence or scope")];
    return NO;
}
- (void)updateFence:(id)fence afterEncoderStages:(NSUInteger)stages {
    if ([self gmCheckFence:fence stages:stages]) [_encoder updateFence:fence afterStages:(MTLRenderStages)stages];
}
- (void)waitForFence:(id)fence beforeEncoderStages:(NSUInteger)stages {
    if ([self gmCheckFence:fence stages:stages]) [_encoder waitForFence:fence beforeStages:(MTLRenderStages)stages];
}
- (void)endEncoding {
    [_encoder endEncoding];
    _encoder = nil;
    _command = nil;
}
@end

@implementation GarnetNativeMTL4CommandBuffer (Render)
- (id)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)d
                                 options:(NSUInteger)options API_AVAILABLE(macos(26.0)) {
    if (![d isKindOfClass:MTL4RenderPassDescriptor.class] || options ||
        d.renderTargetArrayLength > 1 || d.imageblockSampleLength || d.threadgroupMemoryLength ||
        d.rasterizationRateMap || d.visibilityResultBuffer || d.supportColorAttachmentMapping ||
        d.depthAttachment.texture || d.stencilAttachment.texture || [d getSamplePositions:nullptr count:0])
        return nil;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    for (NSUInteger i = 0; i < 8; ++i) {
        auto *a = d.colorAttachments[i];
        if (!a.texture) continue;
        if ((id)a.texture.device != self.device || (a.resolveTexture && (id)a.resolveTexture.device != self.device)) return nil;
        pass.colorAttachments[i] = a;
    }
    pass.renderTargetWidth = d.renderTargetWidth;
    pass.renderTargetHeight = d.renderTargetHeight;
    pass.defaultRasterSampleCount = d.defaultRasterSampleCount;
    GarnetNativeCommandBuffer *cb = [self gmRecordingBuffer];
    GarnetNativeRenderCommandEncoder *encoder = [cb renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return nil;
    return [[GarnetNativeMTL4RenderEncoder alloc] initWithCommand:cb encoder:encoder];
}
- (id)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)d API_AVAILABLE(macos(26.0)) {
    return [self renderCommandEncoderWithDescriptor:d options:0];
}
@end
