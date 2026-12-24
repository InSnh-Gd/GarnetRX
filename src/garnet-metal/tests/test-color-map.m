// SPDX-License-Identifier: MIT
/* Metal 4 color attachment maps: writes, write masks and [[color(n)]] reads follow the map. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <unistd.h>

@interface NSObject (ColorMapProbe)
+ (id)createDefaultDeviceWithError:(NSError **)error;
- (NSError *)error;
@end

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

enum { kSize = 4 };

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "vertex float4 full(uint i [[vertex_id]]) {\n"
     "  return float4(float2(float((i << 1u) & 2u), float(i & 2u)) * 2.0f - 1.0f, 0.0f, 1.0f); }\n"
     "struct Out { float4 a [[color(0)]]; float4 b [[color(1)]]; };\n"
     "fragment Out one() { return {float4(1.0f), float4(2.0f)}; }\n"
     "fragment Out step(float4 a [[color(0)]], float4 b [[color(1)]]) {\n"
     "  return {a * 10.0f + 1.0f, b * 10.0f + 2.0f}; }\n"
     "fragment Out masked() { return {float4(7.0f), float4(9.0f)}; }\n";

API_AVAILABLE(macos(26.0))
static id<MTLRenderPipelineState> pipeline(id<MTL4Compiler> compiler, id<MTLLibrary> lib, NSString *fs,
                                           MTLColorWriteMask mask) {
    MTL4LibraryFunctionDescriptor *v = [MTL4LibraryFunctionDescriptor new];
    v.name = @"full";
    v.library = lib;
    MTL4LibraryFunctionDescriptor *f = [MTL4LibraryFunctionDescriptor new];
    f.name = fs;
    f.library = lib;
    MTL4RenderPipelineDescriptor *d = [MTL4RenderPipelineDescriptor new];
    d.vertexFunctionDescriptor = v;
    d.fragmentFunctionDescriptor = f;
    d.colorAttachmentMappingState = MTL4LogicalToPhysicalColorAttachmentMappingStateInherited;
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    d.colorAttachments[0].writeMask = mask;
    d.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA32Float;
    NSError *error = nil;
    id<MTLRenderPipelineState> state = [compiler newRenderPipelineStateWithDescriptor:d
                                                                 compilerTaskOptions:nil error:&error];
    if (!state) NSLog(@"%@: %@", fs, error);
    return state;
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

static BOOL holds(id<MTLTexture> texture, float r, float others) {
    float pixels[kSize * kSize * 4];
    [texture getBytes:pixels bytesPerRow:kSize * 16 fromRegion:MTLRegionMake2D(0, 0, kSize, kSize) mipmapLevel:0];
    for (int i = 0; i < kSize * kSize * 4; ++i) {
        if (pixels[i] == (i % 4 ? others : r)) continue;
        fprintf(stderr, "component %d is %g, wanted %g\n", i, pixels[i], i % 4 ? others : r);
        return NO;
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
    id<MTLRenderPipelineState> one = pipeline(compiler, lib, @"one", MTLColorWriteMaskAll);
    id<MTLRenderPipelineState> step = pipeline(compiler, lib, @"step", MTLColorWriteMaskAll);
    id<MTLRenderPipelineState> masked = pipeline(compiler, lib, @"masked", MTLColorWriteMaskRed);
    CHECK(one && step && masked);

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:kSize height:kSize mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> first = [dev newTextureWithDescriptor:td];
    id<MTLTexture> second = [dev newTextureWithDescriptor:td];
    CHECK(first && second);
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    pass.supportColorAttachmentMapping = YES;
    for (int i = 0; i < 2; ++i) {
        pass.colorAttachments[i].texture = i ? second : first;
        pass.colorAttachments[i].loadAction = MTLLoadActionClear;
        pass.colorAttachments[i].storeAction = MTLStoreActionStore;
    }
    MTLLogicalToPhysicalColorAttachmentMap *swap = [MTLLogicalToPhysicalColorAttachmentMap new];
    [swap setPhysicalIndex:1 forLogicalIndex:0];
    [swap setPhysicalIndex:0 forLogicalIndex:1];

    [cmd beginCommandBufferWithAllocator:allocator];
    id<MTL4RenderCommandEncoder> e = [cmd renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:one];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; /* 1, 2 */
    [e setColorAttachmentMap:swap];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; /* 2, 1 */
    [e setRenderPipelineState:step];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; /* 22, 11 */
    [e setColorAttachmentMap:nil];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; /* 221, 112 */
    [e endEncoding];
    CHECK(submit(queue, cmd));
    CHECK(holds(first, 221, 221) && holds(second, 112, 112));
    puts("PASS color attachment map moves writes and framebuffer reads");

    for (int i = 0; i < 2; ++i) pass.colorAttachments[i].loadAction = MTLLoadActionLoad;
    [allocator reset];
    [cmd beginCommandBufferWithAllocator:allocator];
    e = [cmd renderCommandEncoderWithDescriptor:pass];
    [e setColorAttachmentMap:swap];
    [e setRenderPipelineState:masked];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    CHECK(submit(queue, cmd));
    CHECK(holds(first, 9, 9) && holds(second, 7, 112));
    puts("PASS the write mask stays with the logical attachment");
    return 0;
}

int main(int argc, const char **argv) {
    if (argc != 2) return 2;
    alarm(60);
    @autoreleasepool {
        if (@available(macOS 26.0, *)) {
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            NSError *error = nil;
            CHECK([bundle loadAndReturnError:&error]);
            id<MTLDevice> device = [[bundle classNamed:@"GarnetDevice"] createDefaultDeviceWithError:&error];
            CHECK(device);
            return run(device);
        }
        return 77;
    }
}
