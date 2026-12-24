// SPDX-License-Identifier: MIT
/* Tile stage bindings, and function tables and added binary functions of render pipelines. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAIL(...) do { fprintf(stderr, "TILE_BINDINGS_FAIL " __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

@protocol FunctionByName
- (id<MTLFunctionHandle>)functionHandleWithName:(NSString *)name stage:(MTLRenderStages)stage;
@end

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "[[visible]] float red(float x) { return x * 0.25f; }\n"
     "[[visible]] float green(float x) { return x * 0.5f; }\n"
     "using Fn = float(float);\n"
     "kernel void tile(device uint *o [[buffer(0)]], constant uint &a [[buffer(1)]], constant uint &b [[buffer(2)]],\n"
     "    visible_function_table<Fn> t [[buffer(3)]], texture2d<float> x [[texture(1)]],\n"
     "    uint2 p [[thread_position_in_grid]]) {\n"
     "  o[p.y * 32 + p.x] = a + b + uint(t[0](4.0f)) + uint(x.read(uint2(0)).x * 255.0f + 0.5f);\n"
     "}\n"
     "vertex float4 full(uint i [[vertex_id]]) {\n"
     "  return float4(float2(float((i << 1u) & 2u), float(i & 2u)) * 2.0f - 1.0f, 0.0f, 1.0f); }\n"
     "fragment float4 shade(visible_function_table<Fn> t [[buffer(0)]], constant uint &n [[buffer(1)]]) {\n"
     "  return float4(t[n](1.0f), 0.0f, 0.0f, 1.0f); }\n";

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-tile-bindings BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        if (!lib) FAIL("%s", error.description.UTF8String);
        id<MTLFunction> red = [lib newFunctionWithName:@"red"], green = [lib newFunctionWithName:@"green"];
        id<MTLCommandQueue> q = [dev newCommandQueue];
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [dev newTextureWithDescriptor:td], source = [dev newTextureWithDescriptor:td];
        uint8_t px[32 * 32 * 4];
        memset(px, 5, sizeof(px));
        [source replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;

        /* A pipeline that starts with one function and gets another; indices of both work. */
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        rd.vertexFunction = [lib newFunctionWithName:@"full"];
        rd.fragmentFunction = [lib newFunctionWithName:@"shade"];
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        MTLLinkedFunctions *linked = [MTLLinkedFunctions new];
        linked.functions = @[ red ];
        rd.fragmentLinkedFunctions = linked;
        MTLRenderPipelineFunctionsDescriptor *more = [MTLRenderPipelineFunctionsDescriptor new];
        more.fragmentAdditionalBinaryFunctions = @[ green ];
        id<MTLRenderPipelineState> closed = [dev newRenderPipelineStateWithDescriptor:rd error:&error];
        if (!closed) FAIL("%s", error.description.UTF8String);
        if ([closed newRenderPipelineStateWithAdditionalBinaryFunctions:more error:&error] || !error)
            FAIL("a closed pipeline accepted another function");
        rd.supportAddingFragmentBinaryFunctions = YES;
        id<MTLRenderPipelineState> base = [dev newRenderPipelineStateWithDescriptor:rd error:&error];
        id<MTLRenderPipelineState> wide = [base newRenderPipelineStateWithAdditionalBinaryFunctions:more error:&error];
        if (!wide) FAIL("%s", error.description.UTF8String);
        MTLVisibleFunctionTableDescriptor *vd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
        vd.functionCount = 2;
        id<MTLVisibleFunctionTable> table = [wide newVisibleFunctionTableWithDescriptor:vd stage:MTLRenderStageFragment];
        id<MTLFunctionHandle> h0 = [(id<FunctionByName>)wide functionHandleWithName:@"red" stage:MTLRenderStageFragment];
        id<MTLFunctionHandle> h1 = [wide functionHandleWithFunction:green stage:MTLRenderStageFragment];
        if (!table || !h0 || !h1) FAIL("no table or handles");
        if ([(id<FunctionByName>)base functionHandleWithName:@"green" stage:MTLRenderStageFragment] ||
            [(id<FunctionByName>)wide functionHandleWithName:@"red" stage:MTLRenderStageVertex])
            FAIL("a handle for a function that is not linked there");
        [table setFunction:h0 atIndex:0];
        [table setFunction:h1 atIndex:1];
        for (uint32_t n = 0; n < 2; ++n) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:wide];
            [e setFragmentVisibleFunctionTable:table atBufferIndex:0];
            [e setFragmentBytes:&n length:4 atIndex:1];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.error) FAIL("%s", cb.error.description.UTF8String);
            [target getBytes:px bytesPerRow:128 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
            if (px[0] != (n ? 128 : 64)) FAIL("function %u gives %d", n, px[0]);
        }

        MTLTileRenderPipelineDescriptor *pd = [MTLTileRenderPipelineDescriptor new];
        pd.tileFunction = [lib newFunctionWithName:@"tile"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.linkedFunctions = linked;
        id<MTLRenderPipelineState> tile = [dev newRenderPipelineStateWithTileDescriptor:pd options:0 reflection:nil error:&error];
        if (!tile) FAIL("tile: %s", error.description.UTF8String);
        vd.functionCount = 1;
        id<MTLVisibleFunctionTable> tt = [tile newVisibleFunctionTableWithDescriptor:vd stage:MTLRenderStageTile];
        [tt setFunction:[tile functionHandleWithFunction:red stage:MTLRenderStageTile] atIndex:0];
        id<MTLBuffer> out = [dev newBufferWithLength:4096 + 256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> args = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared];
        ((uint32_t *)args.contents)[0] = 1000;
        ((uint32_t *)args.contents)[64] = 200;
        const id<MTLBuffer> buffers[3] = {out, args, args};
        const NSUInteger offsets[3] = {0, 0, 0};
        const id<MTLTexture> textures[1] = {source};
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:tile];
        [e setTileBuffers:buffers offsets:offsets withRange:NSMakeRange(0, 3)];
        [e setTileBufferOffset:256 atIndex:0];
        [e setTileBufferOffset:256 atIndex:2];
        [e setTileVisibleFunctionTable:tt atBufferIndex:3];
        [e setTileTextures:textures withRange:NSMakeRange(1, 1)];
        [e setThreadgroupMemoryLength:64 offset:0 atIndex:0];
        [e dispatchThreadsPerTile:MTLSizeMake(e.tileWidth, e.tileHeight, 1)];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.error) FAIL("tile: %s", cb.error.description.UTF8String);
        const uint32_t *o = out.contents;
        for (int i = 0; i < 64; ++i)
            if (o[i]) FAIL("the buffer offset was ignored: word %d is %u", i, o[i]);
        for (int i = 0; i < 1024; ++i)
            if (o[64 + i] != 1000 + 200 + 1 + 5) FAIL("tile thread %d wrote %u", i, o[64 + i]);

        /* An offset without a buffer and too much memory are errors, not faults. */
        for (int bad = 0; bad < 2; ++bad) {
            cb = [q commandBuffer];
            e = [cb renderCommandEncoderWithDescriptor:rp];
            if (bad) [e setThreadgroupMemoryLength:1 << 20 offset:0 atIndex:0];
            else [e setTileBufferOffset:0 atIndex:4];
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (!cb.error) FAIL("bad tile binding %d was accepted", bad);
        }
        printf("TILE_BINDINGS PASS\n");
        return 0;
    }
}
