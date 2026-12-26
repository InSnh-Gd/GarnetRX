// Live check that -enqueue fixes the execution order, whichever thread commits first.
// Build via: bash src/garnet-metal/tests/run-metal-test.sh --build-only enqueue-order <out>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void require(BOOL cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "ENQUEUE_ORDER_FAIL %s\n", msg);
        exit(1);
    }
}

static id<MTLCommandBuffer> copy_step(id<MTLCommandQueue> queue, id<MTLBuffer> chain, NSUInteger step, NSUInteger bytes) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [cb enqueue];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:chain sourceOffset:step * bytes toBuffer:chain destinationOffset:(step + 1) * bytes size:bytes];
    [blit endEncoding];
    return cb;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        require(queue != nil, "no command queue");
        enum { STEPS = 6 };
        const NSUInteger bytes = 1u << 20;

        // Each step copies the previous step's output, so any other order leaves zeros at the end.
        for (int round = 0; round < 50; ++round) {
            id<MTLBuffer> chain = [device newBufferWithLength:(STEPS + 1) * bytes options:MTLResourceStorageModeShared];
            memset(chain.contents, 0, chain.length);
            memset(chain.contents, 0x5a, bytes);
            NSMutableArray<id<MTLCommandBuffer>> *steps = [NSMutableArray array];
            for (NSUInteger step = 0; step < STEPS; ++step) [steps addObject:copy_step(queue, chain, step, bytes)];
            if (round & 1) {
                dispatch_apply(STEPS, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
                    [steps[(i * 5 + round) % STEPS] commit];
                });
            } else {
                for (NSUInteger i = STEPS; i-- > 0;) [steps[i] commit];
            }
            [steps[STEPS - 1] waitUntilCompleted];
            for (id<MTLCommandBuffer> cb in steps)
                require(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "a step did not complete");
            const uint8_t *out = (const uint8_t *)chain.contents + STEPS * bytes;
            require(out[0] == 0x5a && out[bytes - 1] == 0x5a, "steps ran out of enqueue order");
        }

        // A buffer that is enqueued and dropped must not block the ones behind it.
        @autoreleasepool {
            id<MTLCommandBuffer> dropped = [queue commandBufferWithUnretainedReferences];
            [dropped enqueue];
            dropped = nil;
        }
        id<MTLCommandBuffer> last = [queue commandBuffer];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [last addCompletedHandler:^(id<MTLCommandBuffer> cb) { (void)cb; dispatch_semaphore_signal(done); }];
        [last commit];
        require(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0,
                "a dropped command buffer blocked the queue");
        puts("ENQUEUE_ORDER_PASS");
    }
    return 0;
}
