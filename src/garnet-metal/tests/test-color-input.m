// SPDX-License-Identifier: MIT
/* Fragment functions that read their color target through [[color(n)]]. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define FAIL(...) do { fprintf(stderr, "COLOR_INPUT_FAIL " __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

enum { kSize = 32, kDraws = 6 };

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "vertex float4 full(uint i [[vertex_id]]) {\n"
     "  return float4(float2(float((i << 1u) & 2u), float(i & 2u)) * 2.0f - 1.0f, 0.0f, 1.0f); }\n"
     "struct Out { float4 a [[color(0)]]; uint b [[color(1)]]; };\n"
     /* Not commutative, so a draw that misses the one before gives another value. */
     "fragment Out step(float4 p [[position]], float4 a [[color(0)]], uint b [[color(1)]],\n"
     "    constant uint &n [[buffer(0)]]) {\n"
     "  return {float4(a.x * 0.5f + float(n), a.y + p.x, a.z + p.y, a.w), b * 3u + n + uint(p.x)}; }\n"
     "fragment float4 seed(uint s [[sample_id]]) { return float4(float(s + 1u), 0.0f, 0.0f, 1.0f); }\n"
     "fragment float4 twice(float4 a [[color(0)]]) { return a * 2.0f; }\n"
     "kernel void samples(texture2d_ms<float> t [[texture(0)]], device float *o [[buffer(0)]],\n"
     "    uint2 p [[thread_position_in_grid]]) {\n"
     "  for (uint s = 0u; s < 4u; ++s) o[(p.y * 32 + p.x) * 4 + s] = t.read(p, s).x; }\n";

static id<MTLRenderPipelineState> pipeline(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *fs, NSUInteger samples,
                                           MTLPixelFormat a, MTLPixelFormat b) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"full"];
    d.fragmentFunction = [lib newFunctionWithName:fs];
    d.rasterSampleCount = samples;
    d.colorAttachments[0].pixelFormat = a;
    d.colorAttachments[1].pixelFormat = b;
    d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
    NSError *error = nil;
    id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&error];
    if (!p) FAIL("%s: %s", fs.UTF8String, error.description.UTF8String);
    return p;
}

static void finish(id<MTLCommandBuffer> cb, BOOL ok) {
    [cb commit];
    [cb waitUntilCompleted];
    if ((cb.status == MTLCommandBufferStatusCompleted) != ok)
        FAIL("status %d: %s", (int)cb.status, cb.error.description.UTF8String);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-color-input BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        if (!lib) FAIL("%s", error.description.UTF8String);
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLBuffer> out = [dev newBufferWithLength:kSize * kSize * 16 options:MTLResourceStorageModeShared];

        /* Two targets of different types: a level of a mipmapped texture and a slice of an array. */
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:kSize * 2 height:kSize * 2 mipmapped:YES];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> a = [dev newTextureWithDescriptor:td];
        td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:kSize height:kSize mipmapped:NO];
        td.textureType = MTLTextureType2DArray;
        td.arrayLength = 4;
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> b = [dev newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = a;
        rp.colorAttachments[0].level = 1;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(8, 1, 2, 3);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].texture = b;
        rp.colorAttachments[1].slice = 2;
        rp.colorAttachments[1].loadAction = MTLLoadActionClear;
        rp.colorAttachments[1].clearColor = MTLClearColorMake(5, 0, 0, 0);
        rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderPipelineState> step = pipeline(dev, lib, @"step", 1, a.pixelFormat, b.pixelFormat);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:step];
        for (uint32_t n = 0; n < kDraws; ++n) {
            [e setFragmentBytes:&n length:4 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [e endEncoding];
        id<MTLBuffer> ints = [dev newBufferWithLength:kSize * kSize * 4 options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:a sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(kSize, kSize, 1) toBuffer:out destinationOffset:0
       destinationBytesPerRow:kSize * 16 destinationBytesPerImage:kSize * kSize * 16];
        [blit copyFromTexture:b sourceSlice:2 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(kSize, kSize, 1) toBuffer:ints destinationOffset:0
       destinationBytesPerRow:kSize * 4 destinationBytesPerImage:kSize * kSize * 4];
        [blit endEncoding];
        finish(cb, YES);
        for (int y = 0; y < kSize; ++y)
            for (int x = 0; x < kSize; ++x) {
                float w[4] = {8, 1, 2, 3};
                uint32_t i = 5;
                for (uint32_t n = 0; n < kDraws; ++n) {
                    w[0] = w[0] * 0.5f + n;
                    w[1] += x + 0.5f;
                    w[2] += y + 0.5f;
                    i = i * 3 + n + x;
                }
                const float *g = (const float *)out.contents + (y * kSize + x) * 4;
                const uint32_t gi = ((const uint32_t *)ints.contents)[y * kSize + x];
                if (g[0] != w[0] || g[1] != w[1] || g[2] != w[2] || g[3] != w[3] || gi != i)
                    FAIL("%d,%d: %g %g %g %g %u, wanted %g %g %g %g %u", x, y, g[0], g[1], g[2], g[3], gi,
                         w[0], w[1], w[2], w[3], i);
            }

        /* With four samples each one reads its own color. */
        td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:kSize height:kSize mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample;
        td.sampleCount = 4;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *mp = [MTLRenderPassDescriptor renderPassDescriptor];
        mp.colorAttachments[0].texture = ms;
        mp.colorAttachments[0].loadAction = MTLLoadActionClear;
        mp.colorAttachments[0].storeAction = MTLStoreActionStore;
        cb = [q commandBuffer];
        e = [cb renderCommandEncoderWithDescriptor:mp];
        for (int i = 0; i < 3; ++i) {
            [e setRenderPipelineState:pipeline(dev, lib, i ? @"twice" : @"seed", 4, ms.pixelFormat, MTLPixelFormatInvalid)];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [e endEncoding];
        id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
        [c setComputePipelineState:[dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"samples"] error:&error]];
        [c setTexture:ms atIndex:0];
        [c setBuffer:out offset:0 atIndex:0];
        [c dispatchThreads:MTLSizeMake(kSize, kSize, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [c endEncoding];
        finish(cb, YES);
        for (int i = 0; i < kSize * kSize * 4; ++i)
            if (((const float *)out.contents)[i] != 4 * (i % 4 + 1))
                FAIL("pixel %d sample %d is %g", i / 4, i % 4, ((const float *)out.contents)[i]);

        /* An input without its color attachment has nothing to read: no pipeline. */
        MTLRenderPipelineDescriptor *nd = [MTLRenderPipelineDescriptor new];
        nd.vertexFunction = [lib newFunctionWithName:@"full"];
        nd.fragmentFunction = [lib newFunctionWithName:@"step"];
        nd.colorAttachments[0].pixelFormat = a.pixelFormat;
        nd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        error = nil;
        if ([dev newRenderPipelineStateWithDescriptor:nd error:&error] || !error)
            FAIL("a pipeline reads color 1 without having it");

        /* In a layered pass each layer reads its own color, and so does each amplified view. */
        id<MTLLibrary> layered = [dev newLibraryWithSource:
            @"#include <metal_stdlib>\nusing namespace metal;\n"
             "float4 corner(uint i) { return float4(float2(float((i << 1u) & 2u), float(i & 2u)) * 2.0f - 1.0f, 0.0f, 1.0f); }\n"
             "struct V { float4 p [[position]]; uint l [[render_target_array_index]]; };\n"
             "vertex V lv(uint i [[vertex_id]], uint n [[instance_id]]) { return {corner(i), n}; }\n"
             "vertex float4 av(uint i [[vertex_id]]) { return corner(i); }\n"
             "fragment uint mark(V v [[stage_in]]) { return v.l * 10u + 1u; }\n"
             "fragment uint lf(uint a [[color(0)]], float4 p [[position]]) { return a * 3u + uint(p.x); }\n"
            options:nil error:&error];
        if (!layered) FAIL("%s", error.description.UTF8String);
        const BOOL amplified = [dev supportsVertexAmplificationCount:2];
        rp.colorAttachments[0].texture = b;
        rp.colorAttachments[0].level = 0;
        rp.colorAttachments[0].slice = 1;
        rp.colorAttachments[1].texture = nil;
        rp.renderTargetArrayLength = 2;
        id<MTLRenderPipelineState> states[3] = {};
        for (int i = 0; i < 3; ++i) {
            if (i == 2 && !amplified) break;
            MTLRenderPipelineDescriptor *ld = [MTLRenderPipelineDescriptor new];
            ld.vertexFunction = [layered newFunctionWithName:i == 2 ? @"av" : @"lv"];
            ld.fragmentFunction = [layered newFunctionWithName:i ? @"lf" : @"mark"];
            ld.colorAttachments[0].pixelFormat = b.pixelFormat;
            ld.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
            if (i == 2) ld.maxVertexAmplificationCount = 2;
            states[i] = [dev newRenderPipelineStateWithDescriptor:ld error:&error];
            if (!states[i]) FAIL("layered %d: %s", i, error.description.UTF8String);
        }
        cb = [q commandBuffer];
        e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:states[0]]; /* layers 1 and 2 of the texture: 1 and 11 */
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2];
        [e setRenderPipelineState:states[1]];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2];
        if (amplified) {
            const MTLVertexAmplificationViewMapping views[2] = {{0, 0}, {0, 1}};
            [e setRenderPipelineState:states[2]];
            [e setVertexAmplificationCount:2 viewMappings:views];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [e endEncoding];
        blit = [cb blitCommandEncoder];
        for (int layer = 0; layer < 2; ++layer)
            [blit copyFromTexture:b sourceSlice:layer + 1 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(kSize, kSize, 1) toBuffer:layer ? out : ints destinationOffset:0
           destinationBytesPerRow:kSize * 4 destinationBytesPerImage:kSize * kSize * 4];
        [blit endEncoding];
        finish(cb, YES);
        for (int layer = 0; layer < 2; ++layer)
            for (int i = 0; i < kSize * kSize; ++i) {
                const uint32_t x = i % kSize;
                uint32_t wanted = (layer * 10 + 1) * 3 + x;
                if (amplified) wanted = wanted * 3 + x;
                const uint32_t got = ((const uint32_t *)(layer ? out : ints).contents)[i];
                if (got != wanted) FAIL("layer %d pixel %d is %u, wanted %u", layer + 1, i, got, wanted);
            }
        printf("COLOR_INPUT PASS\n");
        return 0;
    }
}
