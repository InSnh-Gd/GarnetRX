// SPDX-License-Identifier: MIT
/* Raster order groups: overlapping fragments read and write shared memory in draw order. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define FAIL(...) do { fprintf(stderr, "%s_FAIL ", kName); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

static const char *const kName = "RASTER_ORDER";
/* value * 3 + layer depends on the order, so one exchanged pair of fragments changes the result. */
static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 p [[position]]; uint layer [[flat]]; };\n"
     "vertex V full(uint i [[vertex_id]], uint inst [[instance_id]]) {\n"
     "  float2 p = float2(float((i << 1u) & 2u), float(i & 2u));\n"
     "  return {float4(p * 2.0f - 1.0f, 0.5f, 1.0f), inst + 1u};\n"
     "}\n"
     "static uint work(uint v, uint n) { for (uint i = 0u; i < n; ++i) v = v * 1664525u + 1013904223u; return v; }\n"
     "fragment void in_buffer(V in [[stage_in]], constant uint &w [[buffer(1)]],\n"
     "                        device uint *b [[buffer(0), raster_order_group(0)]]) {\n"
     "  uint at = uint(in.p.y) * w + uint(in.p.x), old = b[at];\n"
     "  b[at] = old * 3u + in.layer + (work(old, in.layer % 7u * 8u) == 1u ? 1u : 0u);\n"
     "}\n"
     "fragment void unordered(V in [[stage_in]], constant uint &w [[buffer(1)]], device uint *b [[buffer(0)]]) {\n"
     "  uint at = uint(in.p.y) * w + uint(in.p.x), old = b[at];\n"
     "  b[at] = old * 3u + in.layer + (work(old, in.layer % 7u * 8u) == 1u ? 1u : 0u);\n"
     "}\n"
     "fragment float4 in_texture(V in [[stage_in]],\n"
     "                           texture2d<uint, access::read_write> t [[texture(0), raster_order_group(1)]]) {\n"
     "  uint2 at = uint2(in.p.xy);\n"
     "  t.write(uint4(t.read(at).x * 3u + in.layer), at);\n"
     "  return float4(1.0f);\n"
     "}\n"
     "fragment float4 per_sample(V in [[stage_in]], uint s [[sample_id]], constant uint &w [[buffer(1)]],\n"
     "                           device uint *b [[buffer(0), raster_order_group(0)]]) {\n"
     "  uint at = (uint(in.p.y) * w + uint(in.p.x)) * 4u + s;\n"
     "  b[at] = b[at] * 3u + in.layer;\n"
     "  return float4(1.0f);\n"
     "}\n"
     "fragment void odd_layers(V in [[stage_in]], constant uint &w [[buffer(1)]],\n"
     "                         device uint *b [[buffer(0), raster_order_group(0)]]) {\n"
     "  if ((in.layer & 1u) == 0u) discard_fragment();\n"
     "  uint at = uint(in.p.y) * w + uint(in.p.x);\n"
     "  if (in.layer & 1u) b[at] = b[at] * 3u + in.layer;\n"
     "}\n";

enum { SIZE = 256, LAYERS = 96 };

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-raster-order BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        if (!lib) FAIL("%s", error.description.UTF8String);
        if (!dev.rasterOrderGroupsSupported) FAIL("the device answers no");
        id<MTLCommandQueue> q = [dev newCommandQueue];
        struct { const char *name; NSUInteger samples; BOOL color, texture; uint32_t step; } cases[] = {
            {"in_buffer", 1, NO, NO, 1}, {"in_texture", 1, YES, YES, 1},
            {"per_sample", 4, YES, NO, 1}, {"odd_layers", 1, NO, NO, 2},
            {"unordered", 1, NO, NO, 1}, /* shows that this workload does reorder without groups */
        };
        for (int c = 0; c < 5; ++c) {
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = [lib newFunctionWithName:@"full"];
            d.fragmentFunction = [lib newFunctionWithName:@(cases[c].name)];
            if (cases[c].color) d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            d.rasterSampleCount = cases[c].samples;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&error];
            if (!pso) FAIL("%s: %s", cases[c].name, error.description.UTF8String);
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            if (cases[c].color) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor
                    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:SIZE height:SIZE mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget;
                td.storageMode = MTLStorageModePrivate;
                if (cases[c].samples > 1) {
                    td.textureType = MTLTextureType2DMultisample;
                    td.sampleCount = cases[c].samples;
                }
                rp.colorAttachments[0].texture = [dev newTextureWithDescriptor:td];
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            } else {
                rp.renderTargetWidth = rp.renderTargetHeight = SIZE;
                rp.defaultRasterSampleCount = 1;
            }
            const NSUInteger count = SIZE * SIZE * cases[c].samples;
            id<MTLBuffer> buf = [dev newBufferWithLength:count * 4 options:MTLResourceStorageModeShared];
            MTLTextureDescriptor *id32 = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:SIZE height:SIZE mipmapped:NO];
            id32.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id32.storageMode = MTLStorageModePrivate;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:id32];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> clear = [cb blitCommandEncoder];
            [clear copyFromBuffer:buf sourceOffset:0 sourceBytesPerRow:SIZE * 4 sourceBytesPerImage:SIZE * SIZE * 4
                       sourceSize:MTLSizeMake(SIZE, SIZE, 1) toTexture:tex destinationSlice:0 destinationLevel:0
                destinationOrigin:MTLOriginMake(0, 0, 0)];
            [clear endEncoding];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            if (!e) FAIL("%s: no encoder", cases[c].name);
            const uint32_t w = SIZE;
            [e setRenderPipelineState:pso];
            [e setFragmentBuffer:buf offset:0 atIndex:0];
            [e setFragmentBytes:&w length:4 atIndex:1];
            [e setFragmentTexture:tex atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:LAYERS];
            [e endEncoding];
            if (cases[c].texture) {
                id<MTLBlitCommandEncoder> copy = [cb blitCommandEncoder];
                [copy copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(SIZE, SIZE, 1) toBuffer:buf destinationOffset:0
               destinationBytesPerRow:SIZE * 4 destinationBytesPerImage:SIZE * SIZE * 4];
                [copy endEncoding];
            }
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.error) FAIL("%s: %s", cases[c].name, cb.error.description.UTF8String);
            uint32_t want = 0;
            for (uint32_t l = 1; l <= LAYERS; l += cases[c].step) want = want * 3u + l;
            const uint32_t *got = (const uint32_t *)buf.contents;
            NSUInteger bad = 0, first = 0;
            for (NSUInteger i = 0; i < count; ++i)
                if (got[i] != want && bad++ == 0) first = i;
            if (c == 4) {
                printf("without a group %lu of %lu values are out of order\n", (unsigned long)bad, (unsigned long)count);
                continue;
            }
            if (bad) FAIL("%s: %lu of %lu values out of order, first at %lu: %08x, not %08x", cases[c].name,
                          (unsigned long)bad, (unsigned long)count, (unsigned long)first, got[first], want);
        }
        /* There are eight groups. */
        if ([dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
                                       "fragment float4 f(device uint *b [[buffer(0), raster_order_group(8)]]) {\n"
                                       "  return float4(b[0]); }\n" options:nil error:&error])
            FAIL("raster_order_group(8) compiled");
        printf("RASTER_ORDER PASS\n");
        return 0;
    }
}
