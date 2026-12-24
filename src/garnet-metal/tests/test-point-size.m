// SPDX-License-Identifier: MIT
/* Points up to maxPointSize, also when their center is outside the viewport. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define FAIL(...) do { fprintf(stderr, "%s_FAIL ", kName); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

static const char *const kName = "POINT_SIZE";
static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct P { float2 at; float size; float pad; };\n"
     "struct V { float4 p [[position]]; float size [[point_size]]; };\n"
     "vertex V point(constant P &c [[buffer(0)]]) { return {float4(c.at, 0.0f, 1.0f), c.size}; }\n"
     "fragment float4 coord(float2 at [[point_coord]]) { return float4(at, 0.0f, 1.0f); }\n";

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-point-size BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        const float most = ((float (*)(id, SEL))[(NSObject *)dev methodForSelector:NSSelectorFromString(@"maxPointSize")])(
            dev, NSSelectorFromString(@"maxPointSize"));
        if (most != 2048.0f) FAIL("maxPointSize %f", most);
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        if (!lib) FAIL("%s", error.description.UTF8String);
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"point"];
        d.fragmentFunction = [lib newFunctionWithName:@"coord"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&error];
        if (!pso) FAIL("%s", error.description.UTF8String);
        id<MTLCommandQueue> q = [dev newCommandQueue];

        /* cx, cy and size in pixels; the drawn size is at most maxPointSize. */
        const struct { NSUInteger target; float cx, cy, size; } cases[] = {
            {2560, 1280, 1280, 2048}, {2560, 1280, 1280, 511}, {2560, 1280, 1280, 512}, {2560, 1280, 1280, 1000},
            {2560, 1280, 1280, 3000}, /* clamped */
            {512, -300, 256, 2048}, {512, 256, 900, 1024}, {512, 1200, -700, 2048}, /* center outside */
            {512, -300, 256, 200}, {512, 256, 900, 64}, /* does not reach the target */
            {512, 256, 256, 1},
        };
        for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
            const NSUInteger n = cases[c].target, row = n * 16;
            MTLTextureDescriptor *td = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:n height:n mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget;
            td.storageMode = MTLStorageModePrivate;
            id<MTLTexture> t = [dev newTextureWithDescriptor:td];
            id<MTLBuffer> out = [dev newBufferWithLength:row * n options:MTLResourceStorageModeShared];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            const float half = (float)n / 2.0f;
            const float bytes[4] = {cases[c].cx / half - 1.0f, 1.0f - cases[c].cy / half, cases[c].size, 0};
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso];
            [e setVertexBytes:bytes length:16 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
            [e endEncoding];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                    sourceSize:MTLSizeMake(n, n, 1) toBuffer:out destinationOffset:0
        destinationBytesPerRow:row destinationBytesPerImage:row * n];
            [b endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.error) FAIL("%s", cb.error.description.UTF8String);
            const float size = fminf(cases[c].size, most), x0 = cases[c].cx - size / 2, y0 = cases[c].cy - size / 2;
            for (NSUInteger y = 0; y < n; ++y) {
                const float *p = (const float *)((const uint8_t *)out.contents + y * row);
                for (NSUInteger x = 0; x < n; ++x, p += 4) {
                    const float u = ((float)x + 0.5f - x0) / size, v = ((float)y + 0.5f - y0) / size;
                    /* Pixels whose center sits on the border belong to either side. */
                    const float slack = 0.02f / size;
                    if (fabsf(u) < slack || fabsf(u - 1) < slack || fabsf(v) < slack || fabsf(v - 1) < slack) continue;
                    const BOOL in = u > 0 && u < 1 && v > 0 && v < 1;
                    if ((p[3] == 1.0f) != in)
                        FAIL("case %zu: pixel (%lu, %lu) %s", c, (unsigned long)x, (unsigned long)y, in ? "missing" : "drawn");
                    if (in && (fabsf(p[0] - u) > 0.002f || fabsf(p[1] - v) > 0.002f))
                        FAIL("case %zu: point_coord (%f, %f), not (%f, %f)", c, p[0], p[1], u, v);
                }
            }
        }
        printf("POINT_SIZE PASS\n");
        return 0;
    }
}
