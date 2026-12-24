/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Each step reads what the step before it wrote, ordered by a memory barrier, by encoders or by a
 * fence. A missing barrier shows up as a wrong sum; the time shows whether the CPU waits per step.
 *
 * Usage: test-barrier-order [bundle]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void step(device uint *a [[buffer(0)]], device uint *b [[buffer(1)]],\n"
     "                 uint i [[thread_position_in_grid]], uint n [[threads_per_grid]]) {\n"
     "    b[i] = a[(i + 1) % n] + 1;\n"
     "}\n";

int main(int argc, const char **argv) {
    @autoreleasepool {
        id<MTLDevice> device = nil;
        if (argc > 1) {
            [[NSBundle bundleWithPath:@(argv[1])] load];
            device = [NSClassFromString(@"GarnetDevice") new];
        } else {
            device = MTLCreateSystemDefaultDevice();
        }
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        id<MTLComputePipelineState> pipeline =
            library ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"step"] error:&error] : nil;
        if (!pipeline) {
            printf("BARRIER_ORDER_FAIL setup: %s\n", error.description.UTF8String);
            return 1;
        }
        const uint32_t count = 65536, steps = 200;
        id<MTLBuffer> data[2] = {[device newBufferWithLength:count * 4 options:MTLResourceStorageModeShared],
                                 [device newBufferWithLength:count * 4 options:MTLResourceStorageModeShared]};
        id<MTLCommandQueue> queue = [device newCommandQueue];
        const char *names[] = {"memory barrier", "encoders", "fence"};
        for (int mode = 0; mode < 3; ++mode) {
            double best = 1e9;
            for (int round = 0; round < 4; ++round) {
                memset(data[0].contents, 0, count * 4);
                id<MTLFence> fence = [device newFence];
                const CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> encoder = nil;
                for (uint32_t s = 0; s < steps; ++s) {
                    if (!encoder) {
                        encoder = [cb computeCommandEncoderWithDispatchType:
                            mode == 0 ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial];
                        [encoder setComputePipelineState:pipeline];
                        if (mode == 2 && s) [encoder waitForFence:fence];
                    }
                    [encoder setBuffer:data[s & 1] offset:0 atIndex:0];
                    [encoder setBuffer:data[!(s & 1)] offset:0 atIndex:1];
                    [encoder dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                    if (mode == 0) {
                        [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
                    } else {
                        if (mode == 2) [encoder updateFence:fence];
                        [encoder endEncoding];
                        encoder = nil;
                    }
                }
                [encoder endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                best = MIN(best, (CFAbsoluteTimeGetCurrent() - start) * 1e3);
                const uint32_t *out = data[0].contents;
                for (uint32_t i = 0; i < count; ++i) {
                    if (cb.status == MTLCommandBufferStatusCompleted && out[i] == steps) continue;
                    printf("BARRIER_ORDER_FAIL %s: element %u is %u, expected %u (%s)\n", names[mode], i, out[i], steps,
                           cb.error.localizedDescription.UTF8String ?: "no error");
                    return 1;
                }
            }
            printf("%s: %u steps in %.2f ms\n", names[mode], steps, best);
        }
        printf("BARRIER_ORDER_PASS\n");
    }
    return 0;
}
