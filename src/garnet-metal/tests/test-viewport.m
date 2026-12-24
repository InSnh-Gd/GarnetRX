// SPDX-License-Identifier: MIT
/* Draws that change only the viewport: every draw must land, and only inside its viewport. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 p [[position]]; uint vp [[viewport_array_index]]; };\n"
     "vertex float4 full(uint i [[vertex_id]], constant float &reach [[buffer(0)]]) {\n"
     "  float2 p = float2(float((i << 1u) & 2u), float(i & 2u));\n"
     "  return float4(p * reach - 1.0f, 0.0f, 1.0f);\n"
     "}\n"
     "vertex V indexed(uint i [[vertex_id]], uint inst [[instance_id]]) {\n"
     "  float2 p = float2(float((i << 1u) & 2u), float(i & 2u));\n"
     "  return {float4(p * 2.0f - 1.0f, 0.0f, 1.0f), inst};\n"
     "}\n"
     "fragment float4 white() { return float4(1.0f); }\n";

typedef struct { const char *name; NSUInteger size; MTLViewport vp; BOOL draw_full_first; float reach; } Case;

static NSUInteger covered(id<MTLCommandQueue> queue, id<MTLTexture> target, MTLRenderPassDescriptor *pass,
                          void (^draw)(id<MTLRenderCommandEncoder>), MTLRegion inside, NSUInteger *outside) {
    const NSUInteger w = target.width, h = target.height, row = (w * 4 + 255) & ~(NSUInteger)255;
    id<MTLBuffer> out = [queue.device newBufferWithLength:row * h options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    draw(enc);
    [enc endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1) toBuffer:out destinationOffset:0
   destinationBytesPerRow:row destinationBytesPerImage:row * h];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) {
        fprintf(stderr, "VIEWPORT_FAIL %s\n", cb.error.description.UTF8String);
        exit(1);
    }
    NSUInteger in = 0;
    *outside = 0;
    for (NSUInteger y = 0; y < h; ++y) {
        const uint8_t *p = (const uint8_t *)out.contents + y * row;
        for (NSUInteger x = 0; x < w; ++x) {
            if (p[x * 4] != 255) continue;
            const BOOL i = x >= inside.origin.x && x < inside.origin.x + inside.size.width &&
                           y >= inside.origin.y && y < inside.origin.y + inside.size.height;
            in += i ? 1 : 0;
            *outside += i ? 0 : 1;
        }
    }
    return in;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-viewport BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> device = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:kSource options:nil error:&error];
        if (!lib) { fprintf(stderr, "VIEWPORT_FAIL %s\n", error.description.UTF8String); return 1; }
        NSMutableArray<id<MTLRenderPipelineState>> *pso = [NSMutableArray array];
        for (int i = 0; i < 2; ++i) {
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = [lib newFunctionWithName:i ? @"indexed" : @"full"];
            d.fragmentFunction = [lib newFunctionWithName:@"white"];
            d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
            id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:d error:&error];
            if (state) [pso addObject:state];
            else { fprintf(stderr, "VIEWPORT_FAIL %s\n", error.description.UTF8String); return 1; }
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        /* The viewports that keep the center of the target change only the scale registers. */
        static const Case cases[] = {
            {"centered", 12, {2, 2, 8, 8, 0, 1}, NO, 2.0f},
            {"corner", 12, {0, 0, 8, 8, 0, 1}, NO, 2.0f},
            {"depth-range", 12, {0, 0, 12, 12, 0, 0.5}, NO, 2.0f},
            {"after-full-draw", 64, {16, 16, 32, 32, 0, 1}, YES, 2.0f},
            {"wide-triangle", 4096, {0, 0, 4096, 4096, 0, 1}, NO, 60.0f},
        };
        int failures = 0;
        for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
            const Case k = cases[c];
            const int rounds = k.size > 1000 ? 2 : 200;
            for (int r = 0; r < rounds; ++r) @autoreleasepool {
                MTLTextureDescriptor *td = [MTLTextureDescriptor
                    texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:k.size height:k.size mipmapped:NO];
                td.storageMode = MTLStorageModePrivate;
                td.usage = MTLTextureUsageRenderTarget;
                id<MTLTexture> target = [device newTextureWithDescriptor:td];
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = target;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                const MTLRegion in = MTLRegionMake2D(k.vp.originX, k.vp.originY, k.vp.width, k.vp.height);
                NSUInteger outside = 0;
                const NSUInteger n = covered(queue, target, pass, ^(id<MTLRenderCommandEncoder> enc) {
                    [enc setRenderPipelineState:pso[0]];
                    [enc setVertexBytes:&k.reach length:4 atIndex:0];
                    if (k.draw_full_first) {
                        [enc setScissorRect:(MTLScissorRect){16, 16, 1, 1}];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        [enc setScissorRect:(MTLScissorRect){0, 0, k.size, k.size}];
                    }
                    [enc setViewport:k.vp];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                }, in, &outside);
                if (n != in.size.width * in.size.height || outside) {
                    fprintf(stderr, "VIEWPORT_FAIL %s round %d inside=%lu outside=%lu\n", k.name, r,
                            (unsigned long)n, (unsigned long)outside);
                    ++failures;
                    break;
                }
            }
        }
        /* One instance per viewport; together the four quadrants cover everything except the gap. */
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> target = [device newTextureWithDescriptor:td];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        NSUInteger outside = 0;
        const NSUInteger n = covered(queue, target, pass, ^(id<MTLRenderCommandEncoder> enc) {
            const MTLViewport vps[4] = {{0, 0, 16, 16, 0, 1}, {16, 0, 16, 16, 0, 1}, {0, 16, 16, 16, 0, 1},
                                        {24, 24, 8, 8, 0, 1}};
            [enc setRenderPipelineState:pso[1]];
            [enc setViewports:vps count:4];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4];
        }, MTLRegionMake2D(0, 0, 32, 32), &outside);
        if (n != 3 * 256 + 64) {
            fprintf(stderr, "VIEWPORT_FAIL viewport array covered=%lu\n", (unsigned long)n);
            ++failures;
        }
        /* A negative size mirrors the image: the triangle's wide side moves to the other half. */
        for (int flip = 0; flip < 4; ++flip) {
            const BOOL fx = flip & 1, fy = flip & 2;
            const float one = 1.0f;
            const NSUInteger big = covered(queue, target, pass, ^(id<MTLRenderCommandEncoder> enc) {
                [enc setRenderPipelineState:pso[0]];
                [enc setVertexBytes:&one length:4 atIndex:0];
                [enc setViewport:(MTLViewport){fx ? 32 : 0, fy ? 32 : 0, fx ? -32 : 32, fy ? -32 : 32, 0, 1}];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }, MTLRegionMake2D(fx ? 16 : 0, fy ? 0 : 16, 16, 16), &outside);
            if (big != 256 || outside < 200 || outside > 300) {
                fprintf(stderr, "VIEWPORT_FAIL mirror %d corner=%lu rest=%lu\n", flip, (unsigned long)big, (unsigned long)outside);
                ++failures;
            }
        }
        if (!failures) puts("VIEWPORT_PASS");
        return failures ? 1 : 0;
    }
}
