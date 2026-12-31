// Pipelines compile at the same time on several threads, and work keeps running meanwhile.
// Cycles compiles kernels that take half a minute each while it draws the viewport.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdatomic.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static double now(void) { return NSProcessInfo.processInfo.systemUptime; }

/* Slow to compile, and new in every run, so that no cache answers. */
static NSString *slow_source(uint32_t seed) {
    NSMutableString *s = [NSMutableString stringWithString:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "kernel void slow(device float4 *v [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n float4 a = v[i], b = a;\n"];
    for (int n = 0; n < 3000; ++n)
        [s appendFormat:@" if (a.%c > %u.5) { b = sin(a * %d.25 + b); a.yz += fract(b.zx * %d.0); } else { a = mix(a, b.wzyx, %d.0 / 3001.0); }\n",
                        "xyzw"[n % 4], (seed + n * 7919u) % 1000003u, n, n + 3, n];
    [s appendString:@" v[i] = a + b;\n}\n"];
    return s;
}

static double compile_slow(id<MTLDevice> dev, id<MTLLibrary> lib) {
    const double t = now();
    NSError *error = nil;
    id p = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"slow"] error:&error];
    if (!p) printf("%s\n", error.localizedDescription.UTF8String);
    CHECK(p);
    return now() - t;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc > 1) CHECK([[NSBundle bundleWithPath:@(argv[1])] load]);
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        CHECK(dev);
        CHECK(dev.maximumConcurrentCompilationTaskCount >= 2);
        NSError *error = nil;
        id<MTLLibrary> quick = [dev newLibraryWithSource:@"kernel void add(device uint *v [[buffer(0)]], uint i [[thread_position_in_grid]]) { v[i] += 1; }"
                                                 options:nil error:&error];
        id<MTLComputePipelineState> add = [dev newComputePipelineStateWithFunction:[quick newFunctionWithName:@"add"] error:&error];
        CHECK(add);
        enum { kAtOnce = 4 };
        const uint32_t seed = arc4random();
        NSMutableArray<id<MTLLibrary>> *libs = [NSMutableArray array];
        for (uint32_t n = 0; n <= kAtOnce; ++n) {
            [libs addObject:[dev newLibraryWithSource:slow_source(seed + n * 101u) options:nil error:&error]];
            CHECK(libs.count == n + 1);
        }
        const double alone = compile_slow(dev, libs[0]);

        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLBuffer> v = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(v.contents, 0, v.length);
        static atomic_int left = kAtOnce;
        const double start = now();
        for (int n = 1; n <= kAtOnce; ++n)
            [NSThread detachNewThreadWithBlock:^{ compile_slow(dev, libs[n]); atomic_fetch_sub(&left, 1); }];
        double longest = 0;
        uint32_t runs = 0;
        while (atomic_load(&left)) {
            const double t = now();
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:add];
            [e setBuffer:v offset:0 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted);
            longest = MAX(longest, now() - t);
            usleep(1000);
            CHECK(((uint32_t *)v.contents)[63] == ++runs);
        }
        const double together = now() - start;
        printf("one compile %.2f s, %d at once %.2f s, longest small dispatch meanwhile %.1f ms of %u\n",
               alone, kAtOnce, together, longest * 1e3, runs);
        CHECK(alone > 0.2); /* or the numbers below say nothing */
        CHECK(together < alone * (kAtOnce - 0.5));
        CHECK(longest < alone / 2);
        puts("PASS");
    }
    return 0;
}
