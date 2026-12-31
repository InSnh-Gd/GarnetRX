/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_compute_pipeline_spi.mm - Queries of compute pipelines, buffers and textures that Metal
 * declares as required, and new pipelines made by adding binary functions to one.
 */
#import "gm_native_objc_mtl4_internal.h"
#import "gm_native_objc_objects.h"
#import "gm_native_objc_vft.h"

#import <objc/message.h>
#import <objc/runtime.h>

namespace {

char kRequiredSizeKey, kExtensibleKey;

/* A MTL4BinaryFunction wraps the function it was made from. */
NSArray *functions_of(NSArray *added) {
    NSMutableArray *out = [NSMutableArray array];
    for (id f in added)
        [out addObject:[f respondsToSelector:@selector(gmFunction)]
                           ? ((id (*)(id, SEL))objc_msgSend)(f, @selector(gmFunction)) : f];
    return out;
}

id extended_pipeline(GarnetNativeComputePipelineState *pipeline, NSArray *added, NSError **error) {
    if (error) *error = nil;
    MTLComputePipelineDescriptor *base = objc_getAssociatedObject(pipeline, &kExtensibleKey);
    id<MTLDevice> device = (id<MTLDevice>)pipeline.device;
    if (!base || !device) {
        if (error) *error = gm::native::mtl::make_native_objc_error(
            5, @"the pipeline was not created to accept more binary functions");
        return nil;
    }
    MTLComputePipelineDescriptor *d = [base copy];
    MTLLinkedFunctions *linked = d.linkedFunctions ? [d.linkedFunctions copy] : [MTLLinkedFunctions new];
    linked.binaryFunctions = [(linked.binaryFunctions ?: @[]) arrayByAddingObjectsFromArray:functions_of(added)];
    d.linkedFunctions = linked;
    return [device newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:nil error:error];
}

} // namespace

@implementation GarnetNativeComputePipelineState (ProtocolQueries)
- (void)gmApplyDescriptor:(MTLComputePipelineDescriptor *)descriptor {
    [self gmLimitTotalThreads:descriptor.maxTotalThreadsPerThreadgroup];
    if (@available(macOS 26.0, *)) {
        const MTLSize s = descriptor.requiredThreadsPerThreadgroup;
        if (s.width && s.height && s.depth) {
            [self gmLimitTotalThreads:s.width * s.height * s.depth];
            objc_setAssociatedObject(self, &kRequiredSizeKey, [NSValue valueWithBytes:&s objCType:@encode(MTLSize)],
                                     OBJC_ASSOCIATION_RETAIN);
        }
    }
    if (descriptor.supportAddingBinaryFunctions)
        objc_setAssociatedObject(self, &kExtensibleKey, [descriptor copy], OBJC_ASSOCIATION_RETAIN);
}
/* The code sits in the device's shader heap, which is always resident. */
- (NSUInteger)allocatedSize { return 0; }
- (MTLSize)requiredThreadsPerThreadgroup {
    MTLSize s = {0, 0, 0};
    if (NSValue *set = objc_getAssociatedObject(self, &kRequiredSizeKey)) {
        [set getValue:&s size:sizeof(s)];
        return s;
    }
    uint32_t wg[3] = {0u, 0u, 0u};
    [[self gmFunction] gmCopyReqdWGSize:wg];
    return wg[0] ? MTLSizeMake(wg[0], wg[1] ? wg[1] : 1u, wg[2] ? wg[2] : 1u) : s;
}
- (MTLShaderValidation)shaderValidation API_AVAILABLE(macos(15.0)) { return MTLShaderValidationDisabled; }
- (id)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray *)functions error:(NSError **)error {
    return extended_pipeline(self, functions, error);
}
- (id)newComputePipelineStateWithBinaryFunctions:(NSArray *)functions error:(NSError **)error {
    return extended_pipeline(self, functions, error);
}
@end

/* Without a wrapped pipeline this is a cooperative-matrix kernel: no functions, tables or imageblocks. */
@implementation GarnetNativeMTL4ComputePipelineState (ProtocolQueries)
- (NSUInteger)allocatedSize { return 0; }
- (MTLSize)requiredThreadsPerThreadgroup {
    GarnetNativeComputePipelineState *p = [self gmWrapped];
    return p ? [p requiredThreadsPerThreadgroup] : MTLSizeMake(0, 0, 0);
}
- (MTLShaderValidation)shaderValidation API_AVAILABLE(macos(15.0)) { return MTLShaderValidationDisabled; }
- (BOOL)supportIndirectCommandBuffers { return [[self gmWrapped] supportIndirectCommandBuffers]; }
- (id)reflection { return [(id)[self gmWrapped] reflection]; }
- (MTLResourceID)gpuResourceID {
    GarnetNativeComputePipelineState *p = [self gmWrapped];
    return p ? [(id<MTLComputePipelineState>)p gpuResourceID] : MTLResourceID{0ull};
}
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)size {
    return [(id<MTLComputePipelineState>)[self gmWrapped] imageblockMemoryLengthForDimensions:size];
}
- (id)functionHandleWithFunction:(id)function { return [[self gmWrapped] functionHandleWithFunction:function]; }
- (id)functionHandleWithName:(NSString *)name { return [[self gmWrapped] functionHandleWithName:name]; }
- (id)functionHandleWithBinaryFunction:(id)function {
    return [(id)[self gmWrapped] functionHandleWithBinaryFunction:function];
}
- (id)newVisibleFunctionTableWithDescriptor:(id)d { return [[self gmWrapped] newVisibleFunctionTableWithDescriptor:d]; }
- (id)newIntersectionFunctionTableWithDescriptor:(id)d {
    return [[self gmWrapped] newIntersectionFunctionTableWithDescriptor:d];
}
- (id)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray *)functions error:(NSError **)error {
    return extended_pipeline([self gmWrapped], functions, error);
}
- (id)newComputePipelineStateWithBinaryFunctions:(NSArray *)functions error:(NSError **)error {
    return extended_pipeline([self gmWrapped], functions, error);
}
@end

/* There is one device: a buffer has no copy on another one. */
@implementation GarnetNativeBuffer (ProtocolQueries)
- (id)remoteStorageBuffer { return nil; }
- (id)newRemoteBufferViewForDevice:(id)device { (void)device; return nil; }
- (NSInteger)sparseBufferTier { return [self gmSparse] ? 1 : 0; }
@end

@implementation GarnetNativeTexture (ProtocolQueries)
- (MTLTextureCompressionType)compressionType API_AVAILABLE(macos(12.5)) { return MTLTextureCompressionTypeLossless; }
- (NSInteger)sparseTextureTier { return [self gmSparse] ? 1 : 0; }
@end
