// SPDX-License-Identifier: MIT
/* Sample positions programmed by a render pass: coverage, resolve and what the shader interpolates. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define FAIL(...) do { fprintf(stderr, "%s_FAIL ", kName); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

static const char *const kName = "SAMPLE_POSITIONS";
static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 p [[position]]; };\n"
     "struct F { interpolant<float2, interpolation::no_perspective> at [[user(locn0)]]; };\n"
     "struct VO { float4 p [[position]]; float2 at [[user(locn0)]]; };\n"
     /* Covers the pixels left of `right`, in a target 8 pixels wide. */
     "vertex VO box(uint i [[vertex_id]], constant float &right [[buffer(0)]]) {\n"
     "  float2 px = float2((i & 1u) ? right : 0.0f, (i & 2u) ? 8.0f : 0.0f);\n"
     "  return {float4(px.x / 4.0f - 1.0f, 1.0f - px.y / 4.0f, 0.5f, 1.0f), px};\n"
     "}\n"
     "fragment float4 white() { return float4(1.0f); }\n"
     "fragment float4 where(F in [[stage_in]], constant uint &s [[buffer(0)]]) {\n"
     "  return float4(fract(in.at.interpolate_at_sample(s)), 0.0f, 1.0f);\n"
     "}\n"
     "fragment float4 each(V in [[stage_in]], uint s [[sample_id]], device float2 *out [[buffer(0)]]) {\n"
     "  uint2 px = uint2(in.p.xy);\n"
     "  if (all(px == uint2(2u))) out[s] = fract(in.p.xy);\n"
     "  return float4(1.0f);\n"
     "}\n";

enum { SIZE = 8 };
typedef void (^Draw)(id<MTLRenderCommandEncoder>);

static id<MTLRenderPipelineState> pipeline(id<MTLLibrary> lib, NSString *fragment, NSUInteger samples) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"box"];
    d.fragmentFunction = [lib newFunctionWithName:fragment];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    d.rasterSampleCount = samples;
    NSError *error = nil;
    id<MTLRenderPipelineState> p = [lib.device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!p) FAIL("%s", error.description.UTF8String);
    return p;
}

static MTLRenderPassDescriptor *pass_for(id<MTLDevice> dev, NSUInteger samples, id<MTLTexture> *result) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:SIZE height:SIZE mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    *result = [dev newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].texture = *result;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (samples > 1) {
        td.textureType = MTLTextureType2DMultisample;
        td.sampleCount = samples;
        rp.colorAttachments[0].texture = [dev newTextureWithDescriptor:td];
        rp.colorAttachments[0].resolveTexture = *result;
        rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    }
    return rp;
}

static NSData *read_back(id<MTLCommandQueue> q, id<MTLTexture> tex) {
    id<MTLBuffer> out = [q.device newBufferWithLength:256 * SIZE options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(SIZE, SIZE, 1) toBuffer:out destinationOffset:0
   destinationBytesPerRow:256 destinationBytesPerImage:256 * SIZE];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) FAIL("%s", cb.error.description.UTF8String);
    return [NSData dataWithBytes:out.contents length:out.length];
}

static NSData *render(id<MTLCommandQueue> q, NSUInteger samples, const MTLSamplePosition *pos, Draw draw) {
    id<MTLTexture> result = nil;
    MTLRenderPassDescriptor *rp = pass_for(q.device, samples, &result);
    if (pos) [rp setSamplePositions:pos count:samples];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    if (!e) FAIL("no encoder for %lu samples", (unsigned long)samples);
    draw(e);
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) FAIL("%s", cb.error.description.UTF8String);
    return read_back(q, result);
}

static const float *pixel(NSData *d, NSUInteger x, NSUInteger y) {
    return (const float *)((const uint8_t *)d.bytes + y * 256 + x * 16);
}

/* The part of the samples in column 3 a quad ending at x = 3 + edge covers. */
static float expected(const MTLSamplePosition *p, NSUInteger n, float edge) {
    NSUInteger c = 0;
    for (NSUInteger i = 0; i < n; ++i) c += p[i].x < edge ? 1 : 0;
    return (float)c / (float)n;
}

/* The newer command model hands its positions on as well. */
static void mtl4(id<MTLDevice> dev, id<MTLCommandQueue> readback, id<MTLLibrary> lib,
                 const MTLSamplePosition *pos) API_AVAILABLE(macos(26.0)) {
    NSError *error = nil;
    MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
    ad.maxBufferBindCount = 1;
    id<MTL4ArgumentTable> table = [dev newArgumentTableWithDescriptor:ad error:&error];
    id<MTLBuffer> right = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    const float edge = 1.5f / 16.0f;
    *(float *)right.contents = 3.0f + edge;
    [table setAddress:right.gpuAddress atIndex:0];
    id<MTLTexture> result = nil;
    MTLRenderPassDescriptor *old = pass_for(dev, 4, &result);
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    pass.colorAttachments[0] = old.colorAttachments[0];
    [pass setSamplePositions:pos count:4];
    id<MTL4CommandAllocator> allocator = [dev newCommandAllocator];
    id<MTL4CommandQueue> queue = [dev newMTL4CommandQueue];
    id<MTL4CommandBuffer> cb = [dev newCommandBuffer];
    id<MTLSharedEvent> done = [dev newSharedEvent];
    [cb beginCommandBufferWithAllocator:allocator];
    id<MTL4RenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    if (!e) FAIL("no Metal 4 encoder");
    [e setRenderPipelineState:pipeline(lib, @"white", 4)];
    [e setArgumentTable:table atStages:MTLRenderStageVertex];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
    [cb endCommandBuffer];
    [queue commit:(const id<MTL4CommandBuffer>[]){cb} count:1];
    [queue signalEvent:done value:1];
    if (![done waitUntilSignaledValue:1 timeoutMS:5000]) FAIL("the Metal 4 pass did not finish");
    const float got = pixel(read_back(readback, result), 3, 4)[0];
    if (fabsf(got - expected(pos, 4, edge)) > 0.004f) FAIL("Metal 4 pass got %f", got);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-sample-positions BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        if (!lib) FAIL("%s", error.description.UTF8String);
        if (!dev.programmableSamplePositionsSupported) FAIL("the device answers no");
        id<MTLCommandQueue> q = [dev newCommandQueue];

        /* Two patterns per count that no standard pattern matches, on the 1/16 grid. */
        static const MTLSamplePosition kLeft[8] = {{0, 0}, {0.0625f, 0.5f}, {0.125f, 0.25f}, {0.1875f, 0.75f},
                                                   {0.25f, 0.125f}, {0, 0.9375f}, {0.3125f, 0.625f}, {0.0625f, 0.375f}};
        static const MTLSamplePosition kMixed[8] = {{0.9375f, 0.9375f}, {0.125f, 0.125f}, {0.5f, 0}, {0.6875f, 0.3125f},
                                                    {0.0625f, 0.8125f}, {0.8125f, 0.0625f}, {0.4375f, 0.5625f}, {0.25f, 0.75f}};
        for (NSUInteger n = 1; n <= 8; n *= 2) {
            MTLSamplePosition standard[8];
            [dev getDefaultSamplePositions:standard count:n];
            const MTLSamplePosition *sets[3] = {kLeft, kMixed, NULL};
            id<MTLRenderPipelineState> white = pipeline(lib, @"white", n);
            id<MTLRenderPipelineState> each = pipeline(lib, @"each", n);
            id<MTLRenderPipelineState> where = n > 1 ? pipeline(lib, @"where", n) : nil;
            for (int s = n > 1 ? 0 : 2; s < 3; ++s) { /* Metal has no custom positions for one sample */
                const MTLSamplePosition *p = sets[s] ?: standard;
                for (int e = 1; e < 16; e += 3) {
                    const float edge = ((float)e + 0.5f) / 16.0f, right = 3.0f + edge;
                    NSData *d = render(q, n, sets[s], ^(id<MTLRenderCommandEncoder> enc) {
                        [enc setRenderPipelineState:white];
                        [enc setVertexBytes:&right length:4 atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                    });
                    const float got = pixel(d, 3, 4)[0], want = expected(p, n, edge);
                    if (fabsf(got - want) > 0.004f || pixel(d, 2, 4)[0] != 1.0f || pixel(d, 4, 4)[0] != 0.0f)
                        FAIL("samples=%lu set=%d edge=%.3f got %f want %f", (unsigned long)n, s, edge, got, want);
                }
                const float all = 8.0f;
                id<MTLBuffer> seen = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
                render(q, n, sets[s], ^(id<MTLRenderCommandEncoder> enc) {
                    [enc setRenderPipelineState:each];
                    [enc setVertexBytes:&all length:4 atIndex:0];
                    [enc setFragmentBuffer:seen offset:0 atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                });
                const float *f = (const float *)seen.contents;
                for (NSUInteger i = 0; n > 1 && i < n; ++i)
                    if (fabsf(f[i * 2] - p[i].x) > 0.002f || fabsf(f[i * 2 + 1] - p[i].y) > 0.002f)
                        FAIL("samples=%lu set=%d sample %lu runs at (%f, %f), not (%f, %f)", (unsigned long)n, s,
                             (unsigned long)i, f[i * 2], f[i * 2 + 1], p[i].x, p[i].y);
                for (uint32_t i = 0; n > 1 && i < n; ++i) {
                    NSData *d = render(q, n, sets[s], ^(id<MTLRenderCommandEncoder> enc) {
                        [enc setRenderPipelineState:where];
                        [enc setVertexBytes:&all length:4 atIndex:0];
                        [enc setFragmentBytes:&i length:4 atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                    });
                    const float *c = pixel(d, 5, 2);
                    if (fabsf(c[0] - p[i].x) > 0.004f || fabsf(c[1] - p[i].y) > 0.004f)
                        FAIL("samples=%lu set=%d interpolates sample %u at (%f, %f), not (%f, %f)",
                             (unsigned long)n, s, i, c[0], c[1], p[i].x, p[i].y);
                }
            }
        }

        /* Two positions do not fit a target with four samples. */
        id<MTLTexture> t = nil;
        MTLRenderPassDescriptor *rp = pass_for(dev, 4, &t);
        [rp setSamplePositions:kLeft count:2];
        if ([[q commandBuffer] renderCommandEncoderWithDescriptor:rp]) FAIL("a wrong number of positions was accepted");
        if (@available(macOS 26.0, *)) mtl4(dev, q, lib, kLeft);
        printf("SAMPLE_POSITIONS PASS\n");
        return 0;
    }
}
