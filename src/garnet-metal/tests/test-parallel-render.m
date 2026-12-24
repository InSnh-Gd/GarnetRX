// SPDX-License-Identifier: MIT
/* Parallel render encoders (order, bindings, visibility counts and refusals) and the depth bounds test. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define FAIL(...) do { fprintf(stderr, "PARALLEL_RENDER_FAIL " __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

@protocol DepthBounds
- (void)setDepthTestMinBound:(float)minBound maxBound:(float)maxBound;
@end

enum { kSize = 64, kChildren = 8, kDraws = 32 };

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Rect { float4 box; float4 color; };\n" /* box: min and max in pixels */
     "struct V { float4 p [[position]]; float4 c; };\n"
     "vertex V v(uint i [[vertex_id]], constant Rect &r [[buffer(0)]], constant float &z [[buffer(1)]]) {\n"
     "  float2 at = float2(i & 1u ? r.box.z : r.box.x, i & 2u ? r.box.w : r.box.y) / 32.0f - 1.0f;\n"
     "  return {float4(at.x, -at.y, z, 1.0f), r.color};\n"
     "}\n"
     "fragment float4 f(V in [[stage_in]], texture2d<float> t [[texture(0)]]) { return in.c * t.read(uint2(0)); }\n";

typedef struct { float box[4], color[4]; } Rect4;

static id<MTLTexture> texture(id<MTLDevice> dev, MTLPixelFormat format, NSUInteger size, MTLStorageMode mode,
                              MTLTextureUsage usage) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:size
                                                                                 height:size mipmapped:NO];
    td.usage = usage;
    td.storageMode = mode;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    if (!t) FAIL("no texture");
    return t;
}

static void rect(id<MTLRenderCommandEncoder> e, float x0, float y0, float x1, float y1, float z,
                 float r, float g, float b) {
    const Rect4 q = {{x0, y0, x1, y1}, {r, g, b, 1}};
    [e setVertexBytes:&q length:sizeof(q) atIndex:0];
    [e setVertexBytes:&z length:4 atIndex:1];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}

static void finish(id<MTLCommandBuffer> cb, BOOL ok) {
    [cb commit];
    [cb waitUntilCompleted];
    if ((cb.status == MTLCommandBufferStatusCompleted) != ok)
        FAIL("command buffer status %d: %s", (int)cb.status, cb.error.description.UTF8String);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-parallel-render BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        if (!lib) FAIL("%s", error.description.UTF8String);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"v"];
        pd.fragmentFunction = [lib newFunctionWithName:@"f"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&error];
        if (!pso) FAIL("%s", error.description.UTF8String);
        id<MTLCommandQueue> q = [dev newCommandQueue];

        /* One white and one half-bright texture: the children bind different ones at the same slot. */
        NSMutableArray<id<MTLTexture>> *tint = [NSMutableArray array];
        for (int i = 0; i < 2; ++i) {
            const uint8_t v = i ? 128 : 255, px[4] = {v, v, v, 255};
            [tint addObject:texture(dev, MTLPixelFormatRGBA8Unorm, 1, MTLStorageModeShared, MTLTextureUsageShaderRead)];
            [tint[i] replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:px bytesPerRow:4];
        }
        id<MTLTexture> color = texture(dev, MTLPixelFormatRGBA8Unorm, kSize, MTLStorageModeShared, MTLTextureUsageRenderTarget);
        id<MTLTexture> depth = texture(dev, MTLPixelFormatDepth32Float, kSize, MTLStorageModePrivate, MTLTextureUsageRenderTarget);
        id<MTLBuffer> visible = [dev newBufferWithLength:8 * kChildren options:MTLResourceStorageModeShared];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = color;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionUnknown;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
        rp.depthAttachment.texture = depth;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 0.25;
        rp.depthAttachment.storeAction = MTLStoreActionStore;
        rp.visibilityResultBuffer = visible;

        /* Every child covers a row band of its own and, last, the shared band at the bottom, where only
         * the last child in creation order may stay visible. */
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLParallelRenderCommandEncoder> pe = [cb parallelRenderCommandEncoderWithDescriptor:rp];
        if (!pe) FAIL("no parallel encoder");
        [pe setColorStoreAction:MTLStoreActionStore atIndex:0];
        NSMutableArray<id<MTLRenderCommandEncoder>> *children = [NSMutableArray array];
        for (int c = 0; c < kChildren; ++c) {
            [children addObject:[pe renderCommandEncoder]];
        }
        dispatch_apply(kChildren, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t c) {
            id<MTLRenderCommandEncoder> e = children[kChildren - 1 - c]; /* recorded in another order */
            const NSUInteger n = kChildren - 1 - c;
            [e setRenderPipelineState:pso];
            [e setFragmentTexture:tint[n & 1u] atIndex:0];
            [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8 * n];
            for (int d = 0; d < kDraws; ++d)
                rect(e, 2 * d, 6 * n, 2 * d + 2, 6 * n + 6, 0.5f, 1.0f, d & 1, 0);
            [e setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
            rect(e, 0, 48, 64, 64, 0.5f, (float)(n + 1) / 16.0f, 0, 0);
            [e endEncoding];
        });
        [pe endEncoding];
        finish(cb, YES);
        static uint8_t px[kSize][kSize][4];
        [color getBytes:px bytesPerRow:kSize * 4 fromRegion:MTLRegionMake2D(0, 0, kSize, kSize) mipmapLevel:0];
        for (int y = 0; y < 48; ++y)
            for (int x = 0; x < kSize; ++x) {
                const int v = (y / 6) & 1 ? 128 : 255, g = (x / 2) & 1 ? v : 0;
                if (px[y][x][0] != v || px[y][x][1] != g || px[y][x][2])
                    FAIL("pixel %d,%d is %d %d %d", x, y, px[y][x][0], px[y][x][1], px[y][x][2]);
            }
        for (int x = 0; x < kSize; ++x)
            if (px[56][x][0] != 64) FAIL("shared band shows %d, not the last child", px[56][x][0]);
        for (int c = 0; c < kChildren; ++c)
            if (((uint64_t *)visible.contents)[c] != 64 * 6)
                FAIL("child %d counted %llu samples", c, ((uint64_t *)visible.contents)[c]);

        /* The stored depth is 0.25 in the left half and 0.75 in the right; the bounds pick one. */
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> write = [dev newDepthStencilStateWithDescriptor:dd];
        dd.depthWriteEnabled = NO;
        id<MTLDepthStencilState> none = [dev newDepthStencilStateWithDescriptor:dd];
        const struct { float lo, hi; BOOL left, right; } bounds[] = {
            {0, 1, YES, YES}, {0.5f, 1, NO, YES}, {0, 0.5f, YES, NO}, {0.3f, 0.6f, NO, NO}, {0.25f, 0.25f, YES, NO}};
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        for (int t = 0; t < 6; ++t) {
            /* The last round goes back to the full range within the pass. */
            const int b = t < 5 ? t : 1;
            cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso];
            [e setFragmentTexture:tint[0] atIndex:0];
            [e setDepthStencilState:write];
            rect(e, 32, 0, 64, 64, 0.75f, 0, 0, 0);
            [e setDepthStencilState:none];
            [(id<DepthBounds>)e setDepthTestMinBound:bounds[b].lo maxBound:bounds[b].hi];
            if (t == 5) [(id<DepthBounds>)e setDepthTestMinBound:0 maxBound:1];
            rect(e, 0, 0, 64, 64, 0.9f, 1, 0, 0);
            [e endEncoding];
            finish(cb, YES);
            [color getBytes:px bytesPerRow:kSize * 4 fromRegion:MTLRegionMake2D(0, 0, kSize, kSize) mipmapLevel:0];
            const BOOL left = t == 5 || bounds[b].left, right = t == 5 || bounds[b].right;
            if ((px[20][10][0] == 255) != left || (px[20][50][0] == 255) != right)
                FAIL("bounds %g..%g (round %d): left %d right %d", bounds[b].lo, bounds[b].hi, t, px[20][10][0], px[20][50][0]);
        }

        /* Refusals: reversed bounds, and a child that is still open when the parallel encoder ends. */
        cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [(id<DepthBounds>)e setDepthTestMinBound:0.8f maxBound:0.2f];
        [e endEncoding];
        finish(cb, NO);
        cb = [q commandBuffer];
        pe = [cb parallelRenderCommandEncoderWithDescriptor:rp];
        e = [pe renderCommandEncoder];
        [pe endEncoding];
        finish(cb, NO);
        [e endEncoding];
        printf("PARALLEL_RENDER PASS\n");
        return 0;
    }
}
