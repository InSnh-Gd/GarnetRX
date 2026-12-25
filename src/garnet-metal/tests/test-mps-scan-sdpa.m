// SPDX-License-Identifier: MIT
/* Empirical MPSGraph prefix-scan + scaled dot-product attention (SDPA) smoke probe on GarnetDevice.
 * Verifies macOS 26 MPS/MPSGraph executes scan and SDPA cleanly without dispatching Apple-only agx3 kernels. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <MetalPerformanceShadersGraph/MetalPerformanceShadersGraph.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "MPS_SCAN_SDPA_FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int run_scan(id<MTLDevice> dev, id<MTLCommandQueue> queue) {
    const NSUInteger N = 256;
    MPSGraph *graph = [MPSGraph new];
    MPSGraphTensor *x = [graph placeholderWithShape:@[@1, @(N)] dataType:MPSDataTypeFloat32 name:@"x"];
    MPSGraphTensor *y = [graph cumulativeSumWithTensor:x axis:1 exclusive:NO reverse:NO name:@"scan"];
    CHECK(x && y);

    float inBuf[N];
    for (NSUInteger i = 0; i < N; ++i) inBuf[i] = 1.0f;
    NSData *inData = [NSData dataWithBytes:inBuf length:sizeof(inBuf)];
    MPSGraphTensorData *td = [[MPSGraphTensorData alloc] initWithDevice:[MPSGraphDevice deviceWithMTLDevice:dev]
                                                                   data:inData
                                                                  shape:@[@1, @(N)]
                                                               dataType:MPSDataTypeFloat32];
    CHECK(td);

    NSDictionary<MPSGraphTensor *, MPSGraphTensorData *> *res =
        [graph runWithMTLCommandQueue:queue feeds:@{x: td} targetTensors:@[y] targetOperations:nil];
    MPSGraphTensorData *outTd = res[y];
    CHECK(outTd);

    float outBuf[N];
    [[outTd mpsndarray] readBytes:outBuf strideBytes:NULL];
    for (NSUInteger i = 0; i < N; ++i) {
        const float want = (float)(i + 1);
        if (fabsf(outBuf[i] - want) > 1e-3f) {
            fprintf(stderr, "MPS_SCAN_SDPA_FAIL scan[%lu] = %g, want %g\n", (unsigned long)i, outBuf[i], want);
            return 1;
        }
    }
    printf("ok mps_scan (%lu elems)\n", (unsigned long)N);
    return 0;
}

static int run_sdpa(id<MTLDevice> dev, id<MTLCommandQueue> queue) {
    const NSUInteger B = 1, H = 2, S = 16, D = 32;
    const NSUInteger total = B * H * S * D;
    NSArray<NSNumber *> *shape = @[@(B), @(H), @(S), @(D)];

    MPSGraph *graph = [MPSGraph new];
    MPSGraphTensor *q = [graph placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:@"q"];
    MPSGraphTensor *k = [graph placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:@"k"];
    MPSGraphTensor *v = [graph placeholderWithShape:shape dataType:MPSDataTypeFloat32 name:@"v"];
    MPSGraphTensor *o = [graph scaledDotProductAttentionWithQueryTensor:q
                                                              keyTensor:k
                                                            valueTensor:v
                                                             maskTensor:nil
                                                                  scale:(1.0f / sqrtf((float)D))
                                                                   name:@"sdpa"];
    CHECK(q && k && v && o);

    float *zeroBuf = (float *)calloc(total, sizeof(float));
    float *valBuf  = (float *)malloc(total * sizeof(float));
    CHECK(zeroBuf && valBuf);
    for (NSUInteger i = 0; i < total; ++i) valBuf[i] = (float)((i % D) + 1);

    MPSGraphDevice *gdev = [MPSGraphDevice deviceWithMTLDevice:dev];
    MPSGraphTensorData *qTd = [[MPSGraphTensorData alloc] initWithDevice:gdev
                                                                    data:[NSData dataWithBytes:zeroBuf length:total * sizeof(float)]
                                                                   shape:shape
                                                                dataType:MPSDataTypeFloat32];
    MPSGraphTensorData *kTd = [[MPSGraphTensorData alloc] initWithDevice:gdev
                                                                    data:[NSData dataWithBytes:zeroBuf length:total * sizeof(float)]
                                                                   shape:shape
                                                                dataType:MPSDataTypeFloat32];
    MPSGraphTensorData *vTd = [[MPSGraphTensorData alloc] initWithDevice:gdev
                                                                    data:[NSData dataWithBytes:valBuf length:total * sizeof(float)]
                                                                   shape:shape
                                                                dataType:MPSDataTypeFloat32];
    CHECK(qTd && kTd && vTd);

    NSDictionary<MPSGraphTensor *, MPSGraphTensorData *> *res =
        [graph runWithMTLCommandQueue:queue feeds:@{q: qTd, k: kTd, v: vTd} targetTensors:@[o] targetOperations:nil];
    MPSGraphTensorData *outTd = res[o];
    CHECK(outTd);

    float *outBuf = (float *)calloc(total, sizeof(float));
    CHECK(outBuf);
    [[outTd mpsndarray] readBytes:outBuf strideBytes:NULL];
    int failed = 0;
    for (NSUInteger i = 0; i < total; ++i) {
        const float want = (float)((i % D) + 1);
        if (fabsf(outBuf[i] - want) > 1e-2f) {
            fprintf(stderr, "MPS_SCAN_SDPA_FAIL sdpa[%lu] = %g, want %g\n", (unsigned long)i, outBuf[i], want);
            failed = 1;
            break;
        }
    }
    free(zeroBuf);
    free(valBuf);
    free(outBuf);
    if (failed) return 1;
    printf("ok mps_sdpa (%lux%lux%lux%lu)\n", (unsigned long)B, (unsigned long)H, (unsigned long)S, (unsigned long)D);
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) {
            fprintf(stderr, "usage: test-mps-scan-sdpa BUNDLE\n");
            return 2;
        }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        CHECK(dev);
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        CHECK(queue);
        if (run_scan(dev, queue) != 0) return 1;
        if (run_sdpa(dev, queue) != 0) return 1;
        printf("PASS mps scan + sdpa\n");
        return 0;
    }
}
