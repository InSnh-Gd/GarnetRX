/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * A Metal 4 queue runs behind the CPU: commit returns at once, and events, feedback and
 * timestamps follow the work committed before them.
 *
 * Usage: test-metal4-queue-order [bundle]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void slow(device uint *a [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
     "    uint v = i;\n"
     "    for (uint n = 0; n < 60000; ++n) v = v * 1664525 + 1013904223;\n"
     "    a[i] += v == 0 ? 2 : 1;\n"
     "}\n"
     "kernel void step(device uint *a [[buffer(0)]], uint i [[thread_position_in_grid]]) { a[i] += 1; }\n";

#define CHECK(cond, what) do { if (!(cond)) { printf("MTL4_QUEUE_FAIL %s\n", what); return 1; } } while (0)

int main(int argc, const char **argv) {
    if (@available(macOS 26.0, *)) @autoreleasepool {
        id<MTLDevice> device = nil;
        if (argc > 1) {
            [[NSBundle bundleWithPath:@(argv[1])] load];
            device = [NSClassFromString(@"GarnetDevice") new];
        } else {
            device = MTLCreateSystemDefaultDevice();
        }
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        id<MTLComputePipelineState> slow =
            library ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"slow"] error:&error] : nil;
        id<MTLComputePipelineState> step =
            slow ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"step"] error:&error] : nil;
        CHECK(step, error.description.UTF8String ?: "pipelines");

        enum { kThreads = 1 << 20 };
        id<MTLBuffer> data = [device newBufferWithLength:kThreads * 4 options:MTLResourceStorageModeShared];
        volatile uint32_t *out = data.contents;
        id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
        id<MTL4CommandBuffer> cb = [device newCommandBuffer];
        id<MTL4CommandAllocator> allocators[3] = {[device newCommandAllocator], [device newCommandAllocator],
                                                  [device newCommandAllocator]};
        MTLResidencySetDescriptor *rd = [MTLResidencySetDescriptor new];
        id<MTLResidencySet> resident = [device newResidencySetWithDescriptor:rd error:&error];
        [resident addAllocation:data];
        [resident commit];
        [queue addResidencySet:resident];
        MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
        ad.maxBufferBindCount = 1;
        id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:ad error:&error];
        [table setAddress:data.gpuAddress atIndex:0];
        MTL4CounterHeapDescriptor *hd = [MTL4CounterHeapDescriptor new];
        hd.type = MTL4CounterHeapTypeTimestamp;
        hd.count = 2;
        id<MTL4CounterHeap> heap = [device newCounterHeapWithDescriptor:hd error:&error];
        CHECK(queue && cb && table && heap, "Metal 4 objects");

        id<MTLSharedEvent> event = [device newSharedEvent];
        void (^encode)(id<MTL4CommandAllocator>, id<MTLComputePipelineState>, BOOL) =
            ^(id<MTL4CommandAllocator> allocator, id<MTLComputePipelineState> pipeline, BOOL stamps) {
            [allocator reset];
            [cb beginCommandBufferWithAllocator:allocator];
            if (stamps) [cb writeTimestampIntoHeap:heap atIndex:0];
            id<MTL4ComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pipeline];
            [e setArgumentTable:table];
            [e dispatchThreads:MTLSizeMake(kThreads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [e endEncoding];
            if (stamps) [cb writeTimestampIntoHeap:heap atIndex:1];
            [cb endCommandBuffer];
        };

        /* Slow work: commit, signal and feedback. */
        encode(allocators[0], slow, YES);
        __block uint32_t reports = 0, seen = 0;
        dispatch_semaphore_t reported = dispatch_semaphore_create(0);
        MTL4CommitOptions *options = [MTL4CommitOptions new];
        [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
            ++reports;
            seen = feedback.error ? 0 : out[kThreads - 1];
            dispatch_semaphore_signal(reported);
        }];
        const CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
        [queue commit:&cb count:1 options:options];
        [queue signalEvent:event value:1];
        const double returned = (CFAbsoluteTimeGetCurrent() - start) * 1e3;
        CHECK([event waitUntilSignaledValue:1 timeoutMS:5000], "event after slow work");
        const double finished = (CFAbsoluteTimeGetCurrent() - start) * 1e3;
        if (out[0] != 1 || out[kThreads - 1] != 1) {
            const uint32_t first = out[0], last = out[kThreads - 1];
            usleep(200000);
            printf("after %.2f ms: %u %u, later: %u %u, error: %s\n", finished, first, last, out[0], out[kThreads - 1],
                   [[(id)cb valueForKey:@"error"] description].UTF8String ?: "none");
        }
        CHECK(out[0] == 1 && out[kThreads - 1] == 1, "the event came before the work was done");
        CHECK(!dispatch_semaphore_wait(reported, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), "feedback");
        CHECK(reports == 1 && seen == 1, "feedback came too early, twice or with an error");
        printf("commit returned after %.2f ms, the GPU finished after %.2f ms\n", returned, finished);
        CHECK(finished < 4 || returned < finished / 2, "commit waits for the GPU");
        const uint64_t *ticks = [heap resolveCounterRange:NSMakeRange(0, 2)].bytes;
        CHECK(ticks && ticks[0] && ticks[1] > ticks[0], "timestamps");
        const double gpu = (ticks[1] - ticks[0]) * 1e3 / device.queryTimestampFrequency;
        printf("timestamps: %.2f ms\n", gpu);
        CHECK(gpu > finished * 0.3 && gpu < finished * 1.2, "timestamps do not span the work");

        /* Three frames in flight with one command buffer object. */
        enum { kFrames = 200 };
        const CFAbsoluteTime loop = CFAbsoluteTimeGetCurrent();
        for (uint64_t f = 0; f < kFrames; ++f) {
            if (f >= 3) CHECK([event waitUntilSignaledValue:f - 1 timeoutMS:5000], "frame pacing");
            encode(allocators[f % 3], step, NO);
            [queue commit:&cb count:1];
            [queue signalEvent:event value:f + 2];
        }
        CHECK([event waitUntilSignaledValue:kFrames + 1 timeoutMS:5000], "last frame");
        printf("%u frames: %.3f ms each\n", kFrames, (CFAbsoluteTimeGetCurrent() - loop) * 1e3 / kFrames);
        CHECK(out[0] == kFrames + 1 && out[kThreads - 1] == kFrames + 1, "frames lost work");

        /* The queue waits for the CPU without blocking the caller. */
        id<MTLSharedEvent> gate = [device newSharedEvent];
        [queue waitForEvent:gate value:1];
        encode(allocators[0], step, NO);
        [queue commit:&cb count:1];
        [queue signalEvent:event value:1000];
        usleep(30000);
        CHECK(out[0] == kFrames + 1 && event.signaledValue < 1000, "work did not wait for its event");
        gate.signaledValue = 1;
        CHECK([event waitUntilSignaledValue:1000 timeoutMS:5000] && out[0] == kFrames + 2, "work after its event");

        /* A signal alone in a command buffer follows the buffers before it. */
        id<MTLCommandQueue> classic = [device newCommandQueue];
        id<MTLCommandBuffer> work = [classic commandBuffer];
        id<MTLComputeCommandEncoder> e = [work computeCommandEncoder];
        [e setComputePipelineState:slow];
        [e setBuffer:data offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(kThreads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [e endEncoding];
        [work commit];
        id<MTLCommandBuffer> signal = [classic commandBuffer];
        [signal encodeSignalEvent:event value:2000];
        [signal commit];
        CHECK([event waitUntilSignaledValue:2000 timeoutMS:5000] && out[kThreads - 1] == kFrames + 3,
              "the signal overtook the command buffer before it");
        printf("MTL4_QUEUE_PASS\n");
    }
    return 0;
}
