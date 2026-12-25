// SPDX-License-Identifier: MIT
/* Metal 4 color attachment maps + [[color(n)]] inside render indirect command buffers
 * (inherited pipeline, embedded pipelines, overlapping commands, and vertex amplification). */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

@interface NSObject (ColorMapIcbProbe)
- (NSError *)error;
@end

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

enum { kSize = 8 };

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "vertex float4 full(uint i [[vertex_id]]) {\n"
     "  return float4(float2(float((i << 1u) & 2u), float(i & 2u)) * 2.0f - 1.0f, 0.0f, 1.0f); }\n"
     "struct Out { float4 a [[color(0)]]; float4 b [[color(1)]]; };\n"
     "fragment Out seed() { return {float4(1.0f), float4(2.0f)}; }\n"
     "fragment Out step_inh(float4 a [[color(0)]], float4 b [[color(1)]]) {\n"
     "  return {a * 10.0f + 1.0f, b * 10.0f + 2.0f}; }\n"
     "fragment Out step_id(float4 a [[color(0)]], float4 b [[color(1)]]) {\n"
     "  return {a * 10.0f + 3.0f, b * 10.0f + 4.0f}; }\n"
     "vertex float4 amp_full(uint i [[vertex_id]], ushort amp [[amplification_id]]) {\n"
     "  (void)amp;\n"
     "  return float4(float2(float((i << 1u) & 2u), float(i & 2u)) * 2.0f - 1.0f, 0.0f, 1.0f); }\n"
     "struct AmpV { float4 p [[position]]; uint layer [[render_target_array_index]]; };\n"
     "vertex AmpV seed_layers_v(uint i [[vertex_id]], uint inst [[instance_id]]) {\n"
     "  return {float4(float2(float((i << 1u) & 2u), float(i & 2u)) * 2.0f - 1.0f, 0.0f, 1.0f), inst}; }\n"
     "fragment Out seed_layers_f(AmpV v [[stage_in]]) {\n"
     "  float base = float(v.layer + 1u);\n"
     "  return {float4(base), float4(base + 5.0f)}; }\n";

API_AVAILABLE(macos(26.0))
static id<MTLRenderPipelineState> makePipeline(id<MTL4Compiler> compiler, id<MTLLibrary> lib,
                                               NSString *vs, NSString *fs, BOOL inherited,
                                               NSUInteger maxAmp) {
    MTL4LibraryFunctionDescriptor *v = [MTL4LibraryFunctionDescriptor new];
    v.name = vs;
    v.library = lib;
    MTL4LibraryFunctionDescriptor *f = [MTL4LibraryFunctionDescriptor new];
    f.name = fs;
    f.library = lib;
    MTL4RenderPipelineDescriptor *d = [MTL4RenderPipelineDescriptor new];
    d.vertexFunctionDescriptor = v;
    d.fragmentFunctionDescriptor = f;
    d.supportIndirectCommandBuffers = MTL4IndirectCommandBufferSupportStateEnabled;
    d.colorAttachmentMappingState =
        inherited ? MTL4LogicalToPhysicalColorAttachmentMappingStateInherited
                  : MTL4LogicalToPhysicalColorAttachmentMappingStateIdentity;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    d.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA32Float;
    if (maxAmp > 1) d.maxVertexAmplificationCount = maxAmp;
    NSError *error = nil;
    id<MTLRenderPipelineState> p = [compiler newRenderPipelineStateWithDescriptor:d
                                                              compilerTaskOptions:nil error:&error];
    if (!p) NSLog(@"pipeline %@/%@: %@", vs, fs, error);
    return p;
}

API_AVAILABLE(macos(26.0))
static BOOL submit(id<MTL4CommandQueue> queue, id<MTL4CommandBuffer> cmd) {
    [cmd endCommandBuffer];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    MTL4CommitOptions *options = [MTL4CommitOptions new];
    __block BOOL ok = NO;
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        ok = feedback.error == nil;
        if (!ok) NSLog(@"commit %@", feedback.error);
        dispatch_semaphore_signal(done);
    }];
    id<MTL4CommandBuffer> batch[] = {cmd};
    [queue commit:batch count:1 options:options];
    return dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0 && ok &&
           ![(id)cmd error];
}

static BOOL holdsSlice(id<MTLTexture> tex, NSUInteger slice, float expected, const char *label) {
    float px[kSize * kSize * 4];
    [tex getBytes:px bytesPerRow:kSize * 16 bytesPerImage:kSize * kSize * 16
       fromRegion:MTLRegionMake2D(0, 0, kSize, kSize) mipmapLevel:0 slice:slice];
    for (int i = 0; i < kSize * kSize * 4; ++i) {
        if (px[i] != expected) {
            fprintf(stderr, "%s slice %lu comp %d = %g, wanted %g\n",
                    label, (unsigned long)slice, i, px[i], expected);
            return NO;
        }
    }
    return YES;
}

static int run(id<MTLDevice> dev) API_AVAILABLE(macos(26.0)) {
    NSError *error = nil;
    id<MTL4CommandQueue> queue = [dev newMTL4CommandQueue];
    id<MTL4CommandAllocator> allocator = [dev newCommandAllocator];
    id<MTL4CommandBuffer> cmd = [dev newCommandBuffer];
    id<MTL4Compiler> compiler = [dev newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
    CHECK(queue && allocator && cmd && compiler && lib);

    id<MTLRenderPipelineState> seedInh = makePipeline(compiler, lib, @"full", @"seed", YES, 1);
    id<MTLRenderPipelineState> stepInh = makePipeline(compiler, lib, @"full", @"step_inh", YES, 1);
    id<MTLRenderPipelineState> stepId  = makePipeline(compiler, lib, @"full", @"step_id", NO, 1);
    CHECK(seedInh && stepInh && stepId);

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:kSize height:kSize mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> first = [dev newTextureWithDescriptor:td];
    id<MTLTexture> second = [dev newTextureWithDescriptor:td];
    CHECK(first && second);

    MTLLogicalToPhysicalColorAttachmentMap *swap = [MTLLogicalToPhysicalColorAttachmentMap new];
    [swap setPhysicalIndex:1 forLogicalIndex:0];
    [swap setPhysicalIndex:0 forLogicalIndex:1];

    /* 1. Inherited-pipeline render ICB with swapped color map and 3 overlapping [[color(n)]] draws. */
    MTLIndirectCommandBufferDescriptor *inhDesc = [MTLIndirectCommandBufferDescriptor new];
    inhDesc.commandTypes = MTLIndirectCommandTypeDraw;
    inhDesc.inheritPipelineState = YES;
    inhDesc.inheritBuffers = NO;
    id<MTLIndirectCommandBuffer> inhIcb = [dev newIndirectCommandBufferWithDescriptor:inhDesc
                                                                      maxCommandCount:3 options:0];
    CHECK(inhIcb);
    for (NSUInteger i = 0; i < 3; ++i)
        [[inhIcb indirectRenderCommandAtIndex:i] drawPrimitives:MTLPrimitiveTypeTriangle
                                                    vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];

    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    pass.supportColorAttachmentMapping = YES;
    for (int i = 0; i < 2; ++i) {
        pass.colorAttachments[i].texture = i ? second : first;
        pass.colorAttachments[i].loadAction = MTLLoadActionClear;
        pass.colorAttachments[i].storeAction = MTLStoreActionStore;
    }

    [cmd beginCommandBufferWithAllocator:allocator];
    id<MTL4RenderCommandEncoder> e = [cmd renderCommandEncoderWithDescriptor:pass];
    [e setColorAttachmentMap:swap];
    [e setRenderPipelineState:seedInh];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; /* phys (2, 1) */
    [e setRenderPipelineState:stepInh];
    [e executeCommandsInBuffer:inhIcb withRange:NSMakeRange(0, 3)];
    /* 3 steps on swapped (logical 0=phys1, logical 1=phys0):
     * phys1: 1 -> 11 -> 111 -> 1111; phys0: 2 -> 22 -> 222 -> 2222 */
    [e endEncoding];
    CHECK(submit(queue, cmd));
    CHECK(holdsSlice(first, 0, 2222.0f, "inherited-icb first"));
    CHECK(holdsSlice(second, 0, 1111.0f, "inherited-icb second"));

    /* 2. Embedded-pipeline render ICB mixing inherited + identity pipelines under swap,
     *    followed by a post-ICB direct draw to verify curBinding invalidation. */
    MTLIndirectCommandBufferDescriptor *embDesc = [MTLIndirectCommandBufferDescriptor new];
    embDesc.commandTypes = MTLIndirectCommandTypeDraw;
    embDesc.inheritPipelineState = NO;
    embDesc.inheritBuffers = NO;
    id<MTLIndirectCommandBuffer> embIcb = [dev newIndirectCommandBufferWithDescriptor:embDesc
                                                                      maxCommandCount:4 options:0];
    CHECK(embIcb);
    id<MTLRenderPipelineState> seq[4] = {seedInh, stepInh, stepId, stepInh};
    for (NSUInteger i = 0; i < 4; ++i) {
        id<MTLIndirectRenderCommand> c = [embIcb indirectRenderCommandAtIndex:i];
        [c setRenderPipelineState:seq[i]];
        [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    }

    [allocator reset];
    [cmd beginCommandBufferWithAllocator:allocator];
    e = [cmd renderCommandEncoderWithDescriptor:pass];
    [e setColorAttachmentMap:swap];
    [e executeCommandsInBuffer:embIcb withRange:NSMakeRange(0, 4)];
    /* Cmd 0 (seedInh, swap):  phys = (2, 1)
     * Cmd 1 (stepInh, swap):  phys = (22, 11)
     * Cmd 2 (stepId,  ident): phys = (223, 114)
     * Cmd 3 (stepInh, swap):  phys = (2232, 1141) */
    [e setColorAttachmentMap:nil];
    [e setRenderPipelineState:stepId];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    /* Post-ICB direct draw (ident): phys = (22323, 11414) */
    [e endEncoding];
    CHECK(submit(queue, cmd));
    CHECK(holdsSlice(first, 0, 22323.0f, "embedded-icb first"));
    CHECK(holdsSlice(second, 0, 11414.0f, "embedded-icb second"));

    /* 3. Vertex amplification + color map + [[color(n)]] inside an embedded-pipeline render ICB. */
    if ([dev supportsVertexAmplificationCount:2]) {
        id<MTLRenderPipelineState> seedLayers = makePipeline(compiler, lib, @"seed_layers_v", @"seed_layers_f", NO, 1);
        id<MTLRenderPipelineState> ampStepInh = makePipeline(compiler, lib, @"amp_full", @"step_inh", YES, 2);
        id<MTLRenderPipelineState> ampStepId  = makePipeline(compiler, lib, @"amp_full", @"step_id", NO, 2);
        CHECK(seedLayers && ampStepInh && ampStepId);

        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                      width:kSize height:kSize mipmapped:NO];
        ad.textureType = MTLTextureType2DArray;
        ad.arrayLength = 2;
        ad.storageMode = MTLStorageModeShared;
        ad.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> arrA = [dev newTextureWithDescriptor:ad];
        id<MTLTexture> arrB = [dev newTextureWithDescriptor:ad];
        CHECK(arrA && arrB);

        MTL4RenderPassDescriptor *ap = [MTL4RenderPassDescriptor new];
        ap.supportColorAttachmentMapping = YES;
        ap.renderTargetArrayLength = 2;
        for (int i = 0; i < 2; ++i) {
            ap.colorAttachments[i].texture = i ? arrB : arrA;
            ap.colorAttachments[i].loadAction = MTLLoadActionClear;
            ap.colorAttachments[i].storeAction = MTLStoreActionStore;
        }

        id<MTLIndirectCommandBuffer> ampIcb = [dev newIndirectCommandBufferWithDescriptor:embDesc
                                                                          maxCommandCount:2 options:0];
        CHECK(ampIcb);
        id<MTLRenderPipelineState> ampSeq[2] = {ampStepInh, ampStepId};
        for (NSUInteger i = 0; i < 2; ++i) {
            id<MTLIndirectRenderCommand> c = [ampIcb indirectRenderCommandAtIndex:i];
            [c setRenderPipelineState:ampSeq[i]];
            [c drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
        }

        const MTLVertexAmplificationViewMapping views[2] = {{0, 0}, {0, 1}};
        [allocator reset];
        [cmd beginCommandBufferWithAllocator:allocator];
        e = [cmd renderCommandEncoderWithDescriptor:ap];
        [e setRenderPipelineState:seedLayers];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2];
        /* layer 0: phys = (1, 6); layer 1: phys = (2, 7) */
        [e setColorAttachmentMap:swap];
        [e setVertexAmplificationCount:2 viewMappings:views];
        [e executeCommandsInBuffer:ampIcb withRange:NSMakeRange(0, 2)];
        /* Cmd 0 (ampStepInh, swap):  L0 phys = (12, 61),  L1 phys = (22, 71)
         * Cmd 1 (ampStepId,  ident): L0 phys = (123, 614), L1 phys = (223, 714) */
        [e endEncoding];
        CHECK(submit(queue, cmd));
        CHECK(holdsSlice(arrA, 0, 123.0f, "amp-icb arrA"));
        CHECK(holdsSlice(arrB, 0, 614.0f, "amp-icb arrB"));
        CHECK(holdsSlice(arrA, 1, 223.0f, "amp-icb arrA"));
        CHECK(holdsSlice(arrB, 1, 714.0f, "amp-icb arrB"));
    }

    printf("PASS color map render ICB (inherited, embedded, amplified)\n");
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-color-map-icb BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        CHECK(dev);
        if (@available(macos 26.0, *)) return run(dev);
        fprintf(stderr, "macOS 26 required\n");
        return 1;
    }
}
