/*
 * test-icb-patches.m - CPU-recorded patch draws in an indirect command buffer
 * must match the same draws on the encoder, mix with plain draws in one buffer
 * and leave the encoder's own pipeline and buffers in place.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdio.h>

#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "ICB_PATCH_FAIL %s\n", what);                                          \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static NSString *const kSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"[[patch(quad, 4)]] vertex float4 vs_patch(float2 uv [[position_in_patch]]) {\n"
    @"    return float4(uv * 1.4 - 0.7, 0.0, 1.0);\n"
    @"}\n"
    @"vertex float4 vs_plain(uint vid [[vertex_id]], constant float2 *p [[buffer(0)]]) {\n"
    @"    return float4(p[vid], 0.0, 1.0);\n"
    @"}\n"
    @"fragment float4 fs_color(constant float4 &color [[buffer(0)]]) { return color; }\n";

static id<MTLRenderPipelineState> make_pso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *vs,
                                           BOOL patches) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:vs];
    d.fragmentFunction = [lib newFunctionWithName:@"fs_color"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.supportIndirectCommandBuffers = YES;
    if (patches) {
        d.tessellationFactorFormat = MTLTessellationFactorFormatHalf;
        d.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatch;
        d.tessellationOutputWindingOrder = MTLWindingCounterClockwise;
        d.maxTessellationFactor = 16;
        d.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
    }
    NSError *error = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&error];
    if (!pso) fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
    return pso;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        id<MTLDevice> dev = nil;
        if (argc == 2) {
            CHECK([[NSBundle bundleWithPath:@(argv[1])] load], "bundle");
            dev = [[NSClassFromString(@"GarnetDevice") alloc] init];
            if ([(id)dev respondsToSelector:sel_registerName("initLimits")])
                ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
        } else {
            dev = MTLCreateSystemDefaultDevice();
        }
        CHECK(dev, "device");
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSrc options:nil error:&error];
        CHECK(lib, "library");
        id<MTLRenderPipelineState> patch = make_pso(dev, lib, @"vs_patch", YES);
        id<MTLRenderPipelineState> plain = make_pso(dev, lib, @"vs_plain", NO);
        CHECK(patch && plain, "pipelines");

        const uint16_t four = 0x4400u; /* 4.0 as half */
        const uint16_t factors[6] = { four, four, four, four, four, four };
        const float corner[6] = { -1, -1, -0.5f, -1, -1, -0.5f };
        const float red[4] = { 1, 0, 0, 1 }, green[4] = { 0, 1, 0, 1 };
        const MTLResourceOptions shared = MTLResourceStorageModeShared;
        id<MTLBuffer> fb = [dev newBufferWithBytes:factors length:sizeof(factors) options:shared];
        id<MTLBuffer> vb = [dev newBufferWithBytes:corner length:sizeof(corner) options:shared];
        id<MTLBuffer> rb0 = [dev newBufferWithBytes:red length:sizeof(red) options:shared];
        id<MTLBuffer> gb = [dev newBufferWithBytes:green length:sizeof(green) options:shared];

        MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
        desc.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawPatches;
        desc.inheritPipelineState = NO;
        desc.inheritBuffers = NO;
        desc.maxVertexBufferBindCount = 1;
        desc.maxFragmentBufferBindCount = 1;
        id<MTLIndirectCommandBuffer> icb =
            [dev newIndirectCommandBufferWithDescriptor:desc maxCommandCount:2 options:shared];
        CHECK(icb, "indirect command buffer");
        id<MTLIndirectRenderCommand> c0 = [icb indirectRenderCommandAtIndex:0];
        [c0 setRenderPipelineState:patch];
        [c0 setFragmentBuffer:rb0 offset:0 atIndex:0];
        [c0 drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0
          instanceCount:1 baseInstance:0 tessellationFactorBuffer:fb
          tessellationFactorBufferOffset:0 tessellationFactorBufferInstanceStride:0];
        id<MTLIndirectRenderCommand> c1 = [icb indirectRenderCommandAtIndex:1];
        [c1 setRenderPipelineState:plain];
        [c1 setVertexBuffer:vb offset:0 atIndex:0];
        [c1 setFragmentBuffer:gb offset:0 atIndex:0];
        [c1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1
              baseInstance:0];

        /* The same two commands through a copy: far into a buffer of more than 65536
         * commands, then back into a small one. */
        id<MTLIndirectCommandBuffer> large =
            [dev newIndirectCommandBufferWithDescriptor:desc maxCommandCount:100000 options:shared];
        id<MTLIndirectCommandBuffer> back =
            [dev newIndirectCommandBufferWithDescriptor:desc maxCommandCount:2 options:shared];
        CHECK(large && back, "copy destinations");
        id<MTLCommandBuffer> copies = [q commandBuffer];
        id<MTLBlitCommandEncoder> blit = [copies blitCommandEncoder];
        [blit copyIndirectCommandBuffer:icb sourceRange:NSMakeRange(0, 2) destination:large
                       destinationIndex:70000];
        [blit copyIndirectCommandBuffer:large sourceRange:NSMakeRange(70000, 2) destination:back
                       destinationIndex:0];
        [blit endEncoding];
        [copies commit];
        [copies waitUntilCompleted];
        CHECK(copies.status == MTLCommandBufferStatusCompleted && !copies.error,
              copies.error.localizedDescription.UTF8String ?: "copy");

        static uint8_t pixels[4][32 * 32 * 4];
        for (int indirect = 0; indirect < 4; ++indirect) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32
                                         mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget;
            td.storageMode = MTLStorageModeShared;
            id<MTLTexture> target = [dev newTextureWithDescriptor:td];
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            /* The encoder's own state, used again by the last draw. */
            [enc setRenderPipelineState:plain];
            [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc setFragmentBuffer:rb0 offset:0 atIndex:0];
            if (indirect) {
                [enc useResource:fb usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
                [enc executeCommandsInBuffer:indirect == 1 ? icb : indirect == 2 ? large : back
                                   withRange:NSMakeRange(indirect == 2 ? 70000 : 0, 2)];
            } else {
                [enc setRenderPipelineState:patch];
                [enc setTessellationFactorBuffer:fb offset:0 instanceStride:0];
                [enc drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil
                    patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
                [enc setRenderPipelineState:plain];
                [enc setFragmentBuffer:gb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc setFragmentBuffer:rb0 offset:0 atIndex:0];
            }
            /* Top-right corner, outside both draws above. */
            const float last[6] = { 1, 1, 0.75f, 1, 1, 0.75f };
            [enc setVertexBytes:last length:sizeof(last) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error,
                  cb.error.localizedDescription.UTF8String ?: "command buffer");
            [target getBytes:pixels[indirect] bytesPerRow:32 * 4
                  fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
        }
        const uint8_t *mid = &pixels[0][(16 * 32 + 16) * 4], *low = &pixels[0][(30 * 32 + 1) * 4];
        fprintf(stderr, "centre=%u,%u,%u,%u corner=%u,%u,%u,%u\n", mid[0], mid[1], mid[2], mid[3],
                low[0], low[1], low[2], low[3]);
        CHECK(pixels[0][(16 * 32 + 16) * 4] == 255, "the direct patch draw covers the centre");
        CHECK(pixels[0][(30 * 32 + 1) * 4 + 1] == 255, "the direct plain draw covers the corner");
        CHECK(memcmp(pixels[0], pixels[1], sizeof(pixels[0])) == 0, "indirect pixels differ");
        CHECK(memcmp(pixels[0], pixels[2], sizeof(pixels[0])) == 0, "large buffer pixels differ");
        CHECK(memcmp(pixels[0], pixels[3], sizeof(pixels[0])) == 0, "copied pixels differ");
    }
    printf("ICB_PATCH_PASS\n");
    return 0;
}
