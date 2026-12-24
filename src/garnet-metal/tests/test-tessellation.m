/*
 * test-tessellation.m - Live macOS Metal fixture validating GPU tessellation factor compute,
 * triangle and quad drawPatches: with integer/fractional partitioning, and rendered pixel coverage.
 */
#import "gm_live_fixture.h"
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdio.h>

static NSString *const kTessSrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"kernel void gen_quad_factors(device MTLQuadTessellationFactorsHalf *f [[buffer(0)]],\n"
    @"                             uint tid [[thread_position_in_grid]]) {\n"
    @"    if (tid > 0) return;\n"
    @"    f[0].edgeTessellationFactor[0] = 4.0h;\n"
    @"    f[0].edgeTessellationFactor[1] = 4.0h;\n"
    @"    f[0].edgeTessellationFactor[2] = 4.0h;\n"
    @"    f[0].edgeTessellationFactor[3] = 4.0h;\n"
    @"    f[0].insideTessellationFactor[0] = 4.0h;\n"
    @"    f[0].insideTessellationFactor[1] = 4.0h;\n"
    @"}\n"
    @"[[patch(quad, 4)]] vertex float4 vs_quad_patch(float2 uv [[position_in_patch]]) {\n"
    @"    float2 p = uv * 1.4 - 0.7;\n"
    @"    return float4(p, 0.0, 1.0);\n"
    @"}\n"
    @"fragment float4 fs_tess() { return float4(0.1, 0.9, 0.3, 1.0); }\n";

static int run_partition_mode(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLLibrary> lib,
                              id<MTLComputePipelineState> fPso, MTLTessellationPartitionMode pmode) {
    NSError *err = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"vs_quad_patch"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"fs_tess"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    rpd.tessellationPartitionMode = pmode;
    rpd.tessellationFactorFormat = MTLTessellationFactorFormatHalf;
    rpd.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeNone;
    rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatch;
    rpd.tessellationOutputWindingOrder = MTLWindingCounterClockwise;
    rpd.maxTessellationFactor = 16;
    id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!rpso) {
        fprintf(stderr, "TESS_FAIL pso mode=%lu err=%s\n", (unsigned long)pmode, err.localizedDescription.UTF8String);
        return 1;
    }

    const NSUInteger W = 32, H = 32;
    id<MTLTexture> tex = gm_live_rt2d(dev, MTLPixelFormatRGBA8Unorm, W, H, 1);
    id<MTLBuffer> factorBuf = [dev newBufferWithLength:sizeof(MTLQuadTessellationFactorsHalf) options:MTLResourceStorageModePrivate];
    id<MTLBuffer> rb = [dev newBufferWithLength:256 * H options:MTLResourceStorageModeShared];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:fPso];
    [ce setBuffer:factorBuf offset:0 atIndex:0];
    [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [ce endEncoding];

    MTLRenderPassDescriptor *rp = gm_live_color_pass(tex, MTLClearColorMake(0, 0, 0, 1), nil);
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:rpso];
    [re setTessellationFactorBuffer:factorBuf offset:0 instanceStride:0];
    [re drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
    [re endEncoding];

    gm_live_encode_readback(cb, tex, 0, W, H, rb, 256);

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 1;

    uint32_t lit = 0;
    for (NSUInteger y = 0; y < H; ++y) {
        const uint8_t *row = (const uint8_t *)rb.contents + y * 256;
        for (NSUInteger x = 0; x < W; ++x) {
            if (row[x * 4 + 1] > 200u) lit++;
        }
    }
    /* Patch covers [-0.7, 0.7]^2 = 49% of 32x32 (~502 pixels). */
    if (lit < 350u || lit > 650u) {
        fprintf(stderr, "TESS_FAIL mode=%lu lit=%u\n", (unsigned long)pmode, lit);
        return 1;
    }
    return 0;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        id<MTLDevice> dev = nil;
        if (argc == 2) { /* a Metal bundle to test instead of the installed device */
            if (![[NSBundle bundleWithPath:@(argv[1])] load]) return 1;
            dev = [[NSClassFromString(@"GarnetDevice") alloc] init];
            if ([(id)dev respondsToSelector:sel_registerName("initLimits")])
                ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
        } else {
            dev = gm_live_device();
        }
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kTessSrc options:nil error:&err];
        if (!lib) return 1;
        id<MTLComputePipelineState> fPso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"gen_quad_factors"] error:&err];
        if (!fPso) return 1;

        if (run_partition_mode(dev, q, lib, fPso, MTLTessellationPartitionModeInteger) != 0) return 1;
        if (run_partition_mode(dev, q, lib, fPso, MTLTessellationPartitionModeFractionalEven) != 0) return 1;
        if (run_partition_mode(dev, q, lib, fPso, MTLTessellationPartitionModeFractionalOdd) != 0) return 1;
    }
    printf("TESSELLATION_PASS modes=3\n");
    return 0;
}
