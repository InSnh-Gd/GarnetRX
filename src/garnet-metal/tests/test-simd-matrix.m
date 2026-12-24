// simdgroup_float8x8, half8x8 and bfloat8x8 against a CPU product: equal and mixed element types, results
// used as operands, arrays, strides and transposes, threadgroup memory, thread_elements(), large groups.
//   clang -arch x86_64 -fobjc-arc -framework Foundation -framework Metal -o /tmp/t test-simd-matrix.m && /tmp/t GarnetMetal.bundle
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

@interface NSObject (GarnetDevice)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); exit(1); } } while (0)

static NSString *const shaders = @
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "#define ARGS(A, B, D) device A *a [[buffer(0)]], device const B *b [[buffer(1)]], device const float *c [[buffer(2)]], device D *d [[buffer(3)]], constant uint &n [[buffer(4)]]\n"
    "#define LOAD(M, m, p) M m; simdgroup_load(m, p)\n"
    "kernel void mul_f32(ARGS(float, float, float)) { LOAD(simdgroup_float8x8, x, a); LOAD(simdgroup_float8x8, y, b); simdgroup_store(x * y, d); }\n"
    "kernel void mul_f16(ARGS(half, half, half)) { LOAD(simdgroup_half8x8, x, a); LOAD(simdgroup_half8x8, y, b); simdgroup_store(x * y, d); }\n"
    "kernel void mul_bf16(ARGS(bfloat, bfloat, bfloat)) { LOAD(simdgroup_bfloat8x8, x, a); LOAD(simdgroup_bfloat8x8, y, b); simdgroup_store(x * y, d); }\n"
    "kernel void mac_f32(ARGS(float, float, float)) { LOAD(simdgroup_float8x8, x, a); LOAD(simdgroup_float8x8, y, b); LOAD(simdgroup_float8x8, z, c);\n"
    "  simdgroup_float8x8 r; simdgroup_multiply_accumulate(r, x, y, z); simdgroup_store(r, d); }\n"
    "kernel void mac_mixed(ARGS(half, float, float)) { LOAD(simdgroup_half8x8, x, a); LOAD(simdgroup_float8x8, y, b); LOAD(simdgroup_float8x8, z, c);\n"
    "  simdgroup_float8x8 r; simdgroup_multiply_accumulate(r, x, y, z); simdgroup_store(r, d); }\n"
    "kernel void chain_f16(ARGS(half, half, half)) { LOAD(simdgroup_half8x8, x, a); LOAD(simdgroup_half8x8, y, b); simdgroup_store(x * y * y, d); }\n"
    "kernel void array_f32(ARGS(float, float, float)) { simdgroup_float8x8 m[4], s(0); for (uint i = 0; i < 4; i++) simdgroup_load(m[i], a + 64 * i);\n"
    "  LOAD(simdgroup_float8x8, y, b); for (uint i = 0; i < n; i++) { m[i * 3 & 3] = m[i & 3] * y; simdgroup_multiply_accumulate(s, m[(i + 1) & 3], y, s); }\n"
    "  simdgroup_store(s, d); }\n"
    "kernel void array_f16(ARGS(half, half, float)) { simdgroup_half8x8 m[4]; simdgroup_float8x8 s(0); for (uint i = 0; i < 4; i++) simdgroup_load(m[i], a + 64 * i);\n"
    "  LOAD(simdgroup_half8x8, y, b); for (uint i = 0; i < n; i++) simdgroup_multiply_accumulate(s, m[i & 3], y, s); simdgroup_store(s, d); }\n"
    "kernel void transposed(ARGS(float, float, float)) { simdgroup_float8x8 x, y; simdgroup_load(x, a, 16, ulong2(3, 1), true); simdgroup_load(y, b, 16, ulong2(2, 3));\n"
    "  simdgroup_store(x * y, d, 8, ulong2(0, 0), true); }\n"
    "kernel void shared_memory(ARGS(float, float, float), threadgroup float *t [[threadgroup(0)]], ushort i [[thread_index_in_threadgroup]]) {\n"
    "  if (i < 32) { t[8 + 2 * i] = a[2 * i]; t[9 + 2 * i] = a[2 * i + 1]; } threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "  LOAD(simdgroup_float8x8, x, t + 8); LOAD(simdgroup_float8x8, y, b); simdgroup_store(x * y, d); }\n"
    "kernel void elements(ARGS(float, float, float), ushort lane [[thread_index_in_simdgroup]]) { LOAD(simdgroup_float8x8, x, a); LOAD(simdgroup_float8x8, y, b);\n"
    "  threadgroup_barrier(mem_flags::mem_none); x.thread_elements() *= 2.0f; simdgroup_store(x * y, d); }\n"
    // Each simdgroup of a large group multiplies its own matrices.
    "kernel void many_groups(ARGS(half, half, float), uint s [[simdgroup_index_in_threadgroup]]) { LOAD(simdgroup_half8x8, x, a + 64 * s); LOAD(simdgroup_half8x8, y, b + 64 * s);\n"
    "  simdgroup_float8x8 r; simdgroup_multiply(r, x, y); simdgroup_store(r, d + 64 * s); }\n";

enum { kF32, kF16, kBF16, kCount = 64 * 32 };
static unsigned bytes_of(int type) { return type == kF32 ? 4 : 2; }

static void put(uint8_t *p, int type, float v) {
    if (type == kF32) memcpy(p, &v, 4);
    else if (type == kF16) { __fp16 h = v; memcpy(p, &h, 2); }
    else memcpy(p, (uint8_t *)&v + 2, 2); // the test values fit
}
static float get(const uint8_t *p, int type) {
    float v = 0;
    if (type == kF32) memcpy(&v, p, 4);
    else if (type == kF16) { __fp16 h; memcpy(&h, p, 2); v = h; }
    else memcpy((uint8_t *)&v + 2, p, 2);
    return v;
}
static float value(int which, int i) { return (i * 5 + i / 8 * 3 + which * 11) % 7 - 3; }

typedef struct { double e[64]; } Mat;
static Mat source(int which, int first, int stride, BOOL transpose) {
    Mat m;
    for (int r = 0; r < 8; ++r)
        for (int c = 0; c < 8; ++c) m.e[r * 8 + c] = value(which, first + (transpose ? c * stride + r : r * stride + c));
    return m;
}
static Mat mul(Mat a, Mat b, Mat sum) {
    for (int r = 0; r < 8; ++r)
        for (int k = 0; k < 8; ++k)
            for (int c = 0; c < 8; ++c) sum.e[r * 8 + c] += a.e[r * 8 + k] * b.e[k * 8 + c];
    return sum;
}

static id<MTLDevice> device;
static id<MTLLibrary> library;
static id<MTLCommandQueue> queue;

static void check(NSString *name, const int types[4], unsigned threads, uint32_t n, const Mat *want, int count) {
    NSError *error = nil;
    id<MTLComputePipelineState> pso = [device newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:&error];
    if (!pso) { fprintf(stderr, "FAIL %s: %s\n", name.UTF8String, error.description.UTF8String); exit(1); }
    CHECK(pso.threadExecutionWidth == 32);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    id<MTLBuffer> out = nil;
    for (int b = 0; b < 4; ++b) {
        id<MTLBuffer> buffer = [device newBufferWithLength:kCount * 4 options:MTLResourceStorageModeShared];
        for (int i = 0; i < kCount; ++i) put((uint8_t *)buffer.contents + i * bytes_of(types[b]), types[b], b == 3 ? 99 : value(b, i));
        [enc setBuffer:buffer offset:0 atIndex:b];
        out = buffer;
    }
    [enc setBytes:&n length:4 atIndex:4];
    [enc setThreadgroupMemoryLength:512 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(threads, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted);
    for (int i = 0; i < count * 64; ++i) {
        const float got = get((uint8_t *)out.contents + i * bytes_of(types[3]), types[3]);
        if (got == want[i / 64].e[i % 64]) continue;
        fprintf(stderr, "FAIL %s, %u threads: element %d is %f, not %f\n", name.UTF8String, threads, i, got, want[i / 64].e[i % 64]);
        exit(1);
    }
    printf("%s, %u threads: ok\n", name.UTF8String, threads);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc > 1) {
            NSBundle *bundle = [NSBundle bundleWithPath:[NSString stringWithUTF8String:argv[1]]];
            CHECK([bundle load]);
            device = [(id)bundle.principalClass createDefaultDeviceWithError:nil];
        } else device = MTLCreateSystemDefaultDevice();
        CHECK(device);
        NSError *error = nil;
        library = [device newLibraryWithSource:shaders options:nil error:&error];
        if (!library) { fprintf(stderr, "%s\n", error.description.UTF8String); return 1; }
        queue = [device newCommandQueue];

        const Mat zero = {{0}}, a = source(0, 0, 8, NO), b = source(1, 0, 8, NO), c = source(2, 0, 8, NO);
        const Mat ab = mul(a, b, zero), abc = mul(a, b, c), abb = mul(ab, b, zero);
        Mat doubled = ab, m[4], sum = zero, flat = zero, groups[32];
        for (int i = 0; i < 64; ++i) doubled.e[i] *= 2;
        for (int i = 0; i < 4; ++i) m[i] = source(0, 64 * i, 8, NO);
        for (int i = 0; i < 7; ++i) flat = mul(m[i & 3], b, flat);
        for (int i = 0; i < 3; ++i) { m[i * 3 & 3] = mul(m[i & 3], b, zero); sum = mul(m[(i + 1) & 3], b, sum); }
        const Mat product = mul(source(0, 19, 16, YES), source(1, 50, 16, NO), zero);
        Mat turned;
        for (int i = 0; i < 64; ++i) turned.e[i % 8 * 8 + i / 8] = product.e[i];
        for (int i = 0; i < 32; ++i) groups[i] = mul(source(0, 64 * i, 8, NO), source(1, 64 * i, 8, NO), zero);

        const int f32[4] = {kF32, kF32, kF32, kF32}, f16[4] = {kF16, kF16, kF32, kF16}, bf16[4] = {kBF16, kBF16, kF32, kBF16};
        const int mixed[4] = {kF16, kF32, kF32, kF32}, wide[4] = {kF16, kF16, kF32, kF32};
        for (unsigned threads = 32; threads <= 1024; threads *= 4) { // 32, 128, 512
            check(@"mul_f32", f32, threads, 0, &ab, 1);
            check(@"mul_f16", f16, threads, 0, &ab, 1);
            check(@"mul_bf16", bf16, threads, 0, &ab, 1);
            check(@"mac_f32", f32, threads, 0, &abc, 1);
            check(@"mac_mixed", mixed, threads, 0, &abc, 1);
            check(@"chain_f16", f16, threads, 0, &abb, 1);
            check(@"array_f32", f32, threads, 3, &sum, 1);
            check(@"array_f16", wide, threads, 7, &flat, 1);
            check(@"transposed", f32, threads, 0, &turned, 1);
            check(@"shared_memory", f32, threads, 0, &ab, 1);
            check(@"elements", f32, threads, 0, &doubled, 1);
        }
        for (unsigned threads = 32; threads <= 1024; threads *= 2)
            check(@"many_groups", wide, threads, 0, groups, (int)threads / 32);
        printf("PASS\n");
    }
    return 0;
}
