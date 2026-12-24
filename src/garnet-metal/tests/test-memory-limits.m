// SPDX-License-Identifier: MIT
/* The reported memory limits fit the installed memory, and a buffer above 4 GiB is usable to its end. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define FAIL(...) do { fprintf(stderr, "%s_FAIL ", kName); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

static const char *const kName = "MEMORY_LIMITS";

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-memory-limits BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        const uint64_t dedicated = ((uint64_t (*)(id, SEL))objc_msgSend)(dev, sel_registerName("dedicatedMemorySize"));
        const uint64_t work = dev.recommendedMaxWorkingSetSize, most = dev.maxBufferLength;
        printf("dedicated %llu working set %llu max buffer %llu\n", dedicated, work, (unsigned long long)most);
        if (!dedicated || !work || !most || work >= dedicated || most > work) FAIL("inconsistent limits");
        if ([dev newBufferWithLength:most + 4096 options:MTLResourceStorageModePrivate]) FAIL("too large a buffer accepted");

        const NSUInteger size = 5ull << 30;
        if (most < size) { printf("MEMORY_LIMITS PASS (small device)\n"); return 0; }
        id<MTLBuffer> big = [dev newBufferWithLength:size options:MTLResourceStorageModePrivate];
        id<MTLBuffer> out = [dev newBufferWithLength:4 * 4096 options:MTLResourceStorageModeShared];
        if (!big) FAIL("no 5 GiB buffer");
        /* First and last page, both sides of 4 GiB, and a seam between two pieces. */
        const NSUInteger at[4] = {0, size - 4096, (4ull << 30) - 2048, (256ull << 20) - 2048};
        id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        for (int i = 0; i < 4; ++i) [e fillBuffer:big range:NSMakeRange(at[i], 4096) value:(uint8_t)(17 + i)];
        for (int i = 0; i < 4; ++i)
            [e copyFromBuffer:big sourceOffset:at[i] toBuffer:out destinationOffset:i * 4096 size:4096];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.error) FAIL("%s", cb.error.description.UTF8String);
        for (int i = 0; i < 4 * 4096; ++i)
            if (((uint8_t *)out.contents)[i] != 17 + i / 4096) FAIL("byte %d is %u", i, ((uint8_t *)out.contents)[i]);
        printf("MEMORY_LIMITS PASS\n");
        return 0;
    }
}
