// SPDX-License-Identifier: MIT
/* Restart of indexed strips: the default index, an index of the caller's choice, and restart turned off. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>

#define FAIL(...) do { fprintf(stderr, "PRIMITIVE_RESTART_FAIL " __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

@protocol RestartControl
- (void)setPrimitiveRestartEnabled:(BOOL)enabled index:(NSUInteger)index;
@end

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     /* Vertices 0-3 cover x < 6, 4-7 cover x >= 10, 8 sits in between; the target is 16 wide. */
     "vertex float4 strip(uint i [[vertex_id]]) {\n"
     "  if (i > 7u) return float4(0.0f, 1.0f, 0.0f, 1.0f);\n"
     "  float x = (i & 2u ? 6.0f : 0.0f) + (i & 4u ? 10.0f : 0.0f);\n"
     "  return float4(x / 8.0f - 1.0f, (i & 1u) ? 1.0f : -1.0f, 0.0f, 1.0f);\n"
     "}\n"
     "fragment float4 white() { return float4(1.0f); }\n";

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-primitive-restart BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        if (!lib) FAIL("%s", error.description.UTF8String);
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"strip"];
        d.fragmentFunction = [lib newFunctionWithName:@"white"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&error];
        if (!pso) FAIL("%s", error.description.UTF8String);
        id<MTLCommandQueue> q = [dev newCommandQueue];
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;

        const struct { uint32_t between; int override, enabled; uint32_t index; BOOL gap; } cases[] = {
            {0xFFFFFFFFu, 0, 0, 0, YES},       /* strips restart by default */
            {8, 0, 0, 0, NO},                  /* an ordinary index does not */
            {8, 1, 1, 8, YES},                 /* until it is chosen */
            {8, 1, 0, 8, NO},                  /* and restart is on */
            {0xFFFFFFFFu, 1, 1, 0xFFFFFFFFu, YES},
        };
        for (int wide = 0; wide < 2; ++wide) {
            for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
                id<MTLBuffer> ib = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
                for (uint32_t i = 0; i < 9; ++i) {
                    const uint32_t v = i < 4 ? i : i == 4 ? cases[c].between : i - 1;
                    if (wide) ((uint32_t *)ib.contents)[i] = v;
                    else ((uint16_t *)ib.contents)[i] = (uint16_t)v;
                }
                id<MTLTexture> t = [dev newTextureWithDescriptor:td];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = t;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e setRenderPipelineState:pso];
                if (cases[c].override)
                    [(id<RestartControl>)e setPrimitiveRestartEnabled:cases[c].enabled
                                                                index:wide ? cases[c].index : (uint16_t)cases[c].index];
                [e drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9
                               indexType:wide ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
                [e endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.error) FAIL("%s", cb.error.description.UTF8String);
                uint8_t row[64];
                [t getBytes:row bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 6, 16, 1) mipmapLevel:0];
                if (row[3 * 4] != 255 || row[13 * 4] != 255) FAIL("case %zu wide=%d: a strip is missing", c, wide);
                if ((row[8 * 4] == 0) != cases[c].gap) FAIL("case %zu wide=%d: the gap is %s", c, wide, row[8 * 4] ? "drawn" : "empty");
            }
        }
        printf("PRIMITIVE_RESTART PASS\n");
        return 0;
    }
}
