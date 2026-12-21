// Metal 4 matmul2d GEMM correctness and throughput fixture (macOS 26+).
// Build via: bash src/garnet-metal/tests/run-metal-test.sh --build-only metal4-gemm <out>
// Run:       GARNET_METAL4=1 <out>/test-metal4-gemm [--system|--reference|--bundle PATH|--check-bundle PATH]
//                                                   [--variant NAME] [--dtype NAME] [--size NAME] [--mixed] [--no-random] [--check-mismatch]
// Host bundle check (no GPU): <out>/test-metal4-gemm --check-bundle PATH
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4CommitFeedback.h>
#import <Metal/MTL4Compiler.h>
#import <Metal/MTL4ComputeCommandEncoder.h>
#import <Metal/MTL4ComputePipeline.h>
#import <Metal/MTL4Counters.h>
#import <Metal/MTL4LibraryDescriptor.h>
#import <Metal/MTL4LibraryFunctionDescriptor.h>
#import <Metal/MTL4RenderCommandEncoder.h>
#import <Metal/MTL4RenderPass.h>
#import <Metal/MTL4RenderPipeline.h>
#import <Metal/MTLTensor.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "garnet_tensor_matrix_pure.h"

// Keep pure-C MTLDataType constants locked to the macOS Metal SDK headers.
API_AVAILABLE(macos(26.0))
static void check_mtl_data_type_abi(void) {
    _Static_assert(RDNA4_TM_MTL_NONE   == (uint32_t)MTLDataTypeNone,   "MTLDataTypeNone mismatch");
    _Static_assert(RDNA4_TM_MTL_FLOAT  == (uint32_t)MTLDataTypeFloat,  "MTLDataTypeFloat mismatch");
    _Static_assert(RDNA4_TM_MTL_HALF   == (uint32_t)MTLDataTypeHalf,   "MTLDataTypeHalf mismatch");
    _Static_assert(RDNA4_TM_MTL_INT    == (uint32_t)MTLDataTypeInt,    "MTLDataTypeInt mismatch");
    _Static_assert(RDNA4_TM_MTL_UINT   == (uint32_t)MTLDataTypeUInt,   "MTLDataTypeUInt mismatch");
    _Static_assert(RDNA4_TM_MTL_CHAR   == (uint32_t)MTLDataTypeChar,   "MTLDataTypeChar mismatch");
    _Static_assert(RDNA4_TM_MTL_UCHAR  == (uint32_t)MTLDataTypeUChar,  "MTLDataTypeUChar mismatch");
    _Static_assert(RDNA4_TM_MTL_BFLOAT == (uint32_t)MTLDataTypeBFloat, "MTLDataTypeBFloat mismatch");
}

@interface NSObject (GarnetMetal4GemmDebug)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
- (NSString *)rdna4MatmulPath;
- (NSString *)rdna4LastQueueFamily;
- (NSUInteger)rdna4LastSegmentCount;
- (NSString *)rdna4LastSubmittedQueue;
- (uint32_t)gmLastWmmaDispatchCount;
@end

static void failf(const char *msg) __attribute__((noreturn));
static void failf(const char *msg) {
    fprintf(stderr, "METAL4_GEMM_FAIL %s\n", msg);
    _exit(1);
}

static void require_ok(BOOL cond, const char *msg) {
    if (!cond) failf(msg);
}

static NSString *canonical_bundle_path(const char *bundlePath) {
    if (!bundlePath || !bundlePath[0]) return nil;
    char *resolved = realpath(bundlePath, NULL);
    if (!resolved) return nil;
    NSString *path = [NSString stringWithUTF8String:resolved];
    free(resolved);
    return path;
}

static Class load_garnet_device_class(const char *bundlePath) {
    NSString *resolvedPath = canonical_bundle_path(bundlePath);
    require_ok(resolvedPath != nil, "bundle path is missing or inaccessible");
    NSBundle *bundle = [NSBundle bundleWithPath:resolvedPath];
    NSError *loadErr = nil;
    require_ok(bundle && [bundle loadAndReturnError:&loadErr], "failed to load GarnetMetal.bundle");
    Class cls = [bundle classNamed:@"GarnetDevice"];
    require_ok(cls != Nil, "GarnetDevice class missing");
    return cls;
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint16_t f32_to_f16(float value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exp = (int32_t)((bits >> 23) & 0xffu) - 127 + 15;
    uint32_t mant = bits & 0x7fffffu;
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant = (mant | 0x800000u) >> (1 - exp);
        return (uint16_t)(sign | ((mant + 0x1000u) >> 13));
    }
    if (exp >= 31) return (uint16_t)(sign | 0x7c00u);
    return (uint16_t)(sign | ((uint32_t)exp << 10) | ((mant + 0x1000u) >> 13));
}

static float f16_to_f32(uint16_t h) {
    const uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t exp = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 1;
            while ((mant & 0x400u) == 0) {
                mant <<= 1;
                exp--;
            }
            mant &= 0x3ffu;
            bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static uint16_t f32_to_bf16(float value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    const uint32_t lsb = (bits >> 16) & 1u;
    bits += 0x7fffu + lsb;
    return (uint16_t)(bits >> 16);
}

static float bf16_to_f32(uint16_t b) {
    const uint32_t bits = ((uint32_t)b) << 16;
    float out = 0.0f;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static uint64_t xorshift64(uint64_t *state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static int cmp_double(const void *a, const void *b) {
    const double da = *(const double *)a;
    const double db = *(const double *)b;
    return (da > db) - (da < db);
}

typedef struct {
    const char *name;
    uint32_t tileM, tileN, simdgroups;
} GemmVariant;

static const GemmVariant kVariants[] = {
    { "16x16_1",   16,  16, 1 },
    { "32x32_1",   32,  32, 1 },
    { "64x64_4",   64,  64, 4 },
    { "128x64_4", 128,  64, 4 },
    { "128x64_8", 128,  64, 8 },
    { "128x128_4",128, 128, 4 },
    { "128x128_8",128, 128, 8 },
};

typedef enum {
    DTYPE_F16,
    DTYPE_BF16,
    DTYPE_I8,
    DTYPE_U8,
    DTYPE_F16_F16,
    DTYPE_BF16_BF16,
} GemmDtypeId;

typedef struct {
    GemmDtypeId id;
    const char *name;
    const char *mslIn;
    const char *mslOut;
    NSInteger inType;
    NSInteger outType;
    size_t inBytes;
    size_t outBytes;
    bool lowPrecAcc;
    bool isInt;
    bool isUnsigned;
} GemmDtype;

// Metal 26 SDK MTLTensor.h exposes Float32/Float16/BFloat16/Int8/UInt8/Int16/UInt16/Int32/UInt32/Int4/UInt4 only.
// Metal FP8 (e4m3/e5m2) is deferred due to that SDK limit.
static const GemmDtype kDtypes[] API_AVAILABLE(macos(26.0)) = {
    { DTYPE_F16,       "f16",       "half",    "float",   MTLTensorDataTypeFloat16,  MTLTensorDataTypeFloat32,  2, 4, false, false, false },
    { DTYPE_BF16,      "bf16",      "bfloat",  "float",   MTLTensorDataTypeBFloat16, MTLTensorDataTypeFloat32,  2, 4, false, false, false },
    { DTYPE_I8,        "i8",        "int8_t",  "int32_t", MTLTensorDataTypeInt8,     MTLTensorDataTypeInt32,    1, 4, false, true,  false },
    { DTYPE_U8,        "u8",        "uint8_t", "int32_t", MTLTensorDataTypeUInt8,    MTLTensorDataTypeInt32,    1, 4, false, true,  true  },
    { DTYPE_F16_F16,   "f16_f16",   "half",    "half",    MTLTensorDataTypeFloat16,  MTLTensorDataTypeFloat16,  2, 2, true,  false, false },
    { DTYPE_BF16_BF16, "bf16_bf16", "bfloat",  "bfloat",  MTLTensorDataTypeBFloat16, MTLTensorDataTypeBFloat16, 2, 2, true,  false, false },
};

typedef struct {
    const char *name;
    uint32_t M, N, K;
    uint32_t batchDispatches;
} GemmSize;

static const GemmSize kSizes[] = {
    { "ragged", 67, 131, 95, 1 },
    { "512x8",  512,  512,  512, 8 },
    { "2048",  2048, 2048, 2048, 1 },
    { "4096",  4096, 4096, 4096, 1 },
};

static id<MTLDevice> create_garnet_device(Class cls) {
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (iokit) {
        typedef CFMutableDictionaryRef (*match_fn)(const char *);
        typedef uint32_t (*get_fn)(uint32_t, CFDictionaryRef);
        typedef int (*rel_fn)(uint32_t);
        match_fn matching = (match_fn)dlsym(iokit, "IOServiceMatching");
        get_fn getSvc = (get_fn)dlsym(iokit, "IOServiceGetMatchingService");
        rel_fn relObj = (rel_fn)dlsym(iokit, "IOObjectRelease");
        if (matching && getSvc && relObj) {
            uint32_t port = getSvc(0u, matching("GarnetAccelerator"));
            if (port) {
                id dev = [[cls alloc] initWithAcceleratorPort:port];
                relObj(port);
                if (dev) return (id<MTLDevice>)dev;
            }
        }
    }
    return (id<MTLDevice>)[cls new];
}

// Bounded integer-valued data generators.
// Low-precision accumulators (f16_f16 / bf16_bf16) alternate signs in adjacent K pairs after k=15
// so every partial sum stays within [-25, +25] (<= 256) regardless of hardware reduction order.
static int exact_a_val(const GemmDtype *dt, uint32_t r, uint32_t k, uint32_t K) {
    if (dt->lowPrecAcc) {
        if (k < 16u) return (int)((r + 3u * k) % 3u) - 1;
        const uint32_t blk = k >> 4;
        const uint32_t pair = (k & 15u) >> 1;
        const int v = ((r + blk + pair) & 1u) ? 1 : -1;
        return (k & 1u) ? -v : v;
    }
    const uint32_t j = k & 15u;
    if (dt->isUnsigned) {
        if (k == K - 1u) return (K % 16u ? 240 : 0) + (int)((r * 7u + 1u) % 5u);
        return (int)((r * 3u + j * 5u) % 5u);
    }
    if (k == K - 1u) return (int)((r * 7u + 1u) % 5u) - 2;
    return (int)((r * 3u + j * 5u) % 5u) - 2;
}

static int exact_b_val(const GemmDtype *dt, uint32_t k, uint32_t c, uint32_t K) {
    if (dt->lowPrecAcc) {
        if (k < 16u) return (int)((k + 5u * c) % 3u) - 1;
        if (k == K - 1u) return 0;
        const uint32_t blk = k >> 4;
        const uint32_t pair = (k & 15u) >> 1;
        return ((c + blk + pair) & 1u) ? 1 : -1;
    }
    const uint32_t j = k & 15u;
    if (dt->isUnsigned) return (K % 16u && k == K - 1u ? 160 : 0) + (int)((j * 7u + c * 11u) % 5u);
    return (int)((j * 7u + c * 11u) % 5u) - 2;
}

static int64_t exact_ref_cell(const GemmDtype *dt, uint32_t r, uint32_t c, uint32_t K) {
    if (K % 16u) {
        int64_t sum = 0;
        for (uint32_t k = 0; k < K; ++k)
            sum += (int64_t)exact_a_val(dt, r, k, K) * exact_b_val(dt, k, c, K);
        return sum;
    }
    if (dt->lowPrecAcc) {
        int64_t sum = 0;
        for (uint32_t k = 0; k < 16u && k < K; ++k)
            sum += (int64_t)exact_a_val(dt, r, k, K) * (int64_t)exact_b_val(dt, k, c, K);
        if (K >= 32u) {
            const uint32_t lastBlk = (K >> 4) - 1u;
            const int v = ((r + lastBlk + 7u) & 1u) ? 1 : -1;
            const int w = ((c + lastBlk + 7u) & 1u) ? 1 : -1;
            sum += (int64_t)v * (int64_t)w;
        }
        return sum;
    }
    int64_t tileSum = 0;
    for (uint32_t j = 0; j < 16u; ++j) {
        const int av = dt->isUnsigned ? (int)((r * 3u + j * 5u) % 5u) : (int)((r * 3u + j * 5u) % 5u) - 2;
        const int bv = dt->isUnsigned ? (int)((j * 7u + c * 11u) % 5u) : (int)((j * 7u + c * 11u) % 5u) - 2;
        tileSum += (int64_t)av * (int64_t)bv;
    }
    const int aBase15 = dt->isUnsigned ? (int)((r * 3u + 15u * 5u) % 5u) : (int)((r * 3u + 15u * 5u) % 5u) - 2;
    const int aLast = exact_a_val(dt, r, K - 1u, K);
    const int bLast = exact_b_val(dt, K - 1u, c, K);
    return (int64_t)(K / 16u) * tileSum + (int64_t)(aLast - aBase15) * (int64_t)bLast;
}

static void write_elem(const GemmDtype *dt, void *dst, size_t idx, float val) {
    switch (dt->id) {
    case DTYPE_F16:
    case DTYPE_F16_F16:
        ((uint16_t *)dst)[idx] = f32_to_f16(val);
        break;
    case DTYPE_BF16:
    case DTYPE_BF16_BF16:
        ((uint16_t *)dst)[idx] = f32_to_bf16(val);
        break;
    case DTYPE_I8:
        ((int8_t *)dst)[idx] = (int8_t)(int)val;
        break;
    case DTYPE_U8:
        ((uint8_t *)dst)[idx] = (uint8_t)(int)val;
        break;
    }
}

static double read_in_elem(const GemmDtype *dt, const void *src, size_t idx) {
    switch (dt->id) {
    case DTYPE_F16:
    case DTYPE_F16_F16:
        return (double)f16_to_f32(((const uint16_t *)src)[idx]);
    case DTYPE_BF16:
    case DTYPE_BF16_BF16:
        return (double)bf16_to_f32(((const uint16_t *)src)[idx]);
    case DTYPE_I8:
        return (double)((const int8_t *)src)[idx];
    case DTYPE_U8:
        return (double)((const uint8_t *)src)[idx];
    }
    return 0.0;
}

static double read_out_elem(const GemmDtype *dt, const void *src, size_t idx) {
    switch (dt->id) {
    case DTYPE_F16:
    case DTYPE_BF16:
        return (double)((const float *)src)[idx];
    case DTYPE_I8:
    case DTYPE_U8:
        return (double)((const int32_t *)src)[idx];
    case DTYPE_F16_F16:
        return (double)f16_to_f32(((const uint16_t *)src)[idx]);
    case DTYPE_BF16_BF16:
        return (double)bf16_to_f32(((const uint16_t *)src)[idx]);
    }
    return 0.0;
}

static void fill_exact_inputs(const GemmDtype *dt, void *aBuf, void *bBuf,
                              uint32_t M, uint32_t N, uint32_t K,
                              uint32_t pitchA, uint32_t pitchB) {
    for (uint32_t r = 0; r < M; ++r)
        for (uint32_t k = 0; k < K; ++k)
            write_elem(dt, aBuf, (size_t)r * pitchA + k, (float)exact_a_val(dt, r, k, K));
    for (uint32_t k = 0; k < K; ++k)
        for (uint32_t c = 0; c < N; ++c)
            write_elem(dt, bBuf, (size_t)k * pitchB + c, (float)exact_b_val(dt, k, c, K));

    // Self-check closed-form oracle against direct summation on 16 probe cells.
    for (uint32_t p = 0; p < 16u; ++p) {
        const uint32_t r = (p * 37u) % M;
        const uint32_t c = (p * 53u) % N;
        double brute = 0.0;
        for (uint32_t k = 0; k < K; ++k)
            brute += read_in_elem(dt, aBuf, (size_t)r * pitchA + k) *
                     read_in_elem(dt, bBuf, (size_t)k * pitchB + c);
        const int64_t ref = exact_ref_cell(dt, r, c, K);
        require_ok(brute == (double)ref, "internal exact oracle self-check mismatch");
    }
}

static bool verify_exact_output(const GemmDtype *dt, const void *cBuf,
                                uint32_t M, uint32_t N, uint32_t K, uint32_t pitchC) {
    for (uint32_t r = 0; r < M; ++r) {
        for (uint32_t c = 0; c < N; ++c) {
            const int64_t expected = exact_ref_cell(dt, r, c, K);
            const size_t idx = (size_t)r * pitchC + c;
            if (dt->isInt) {
                const int32_t got = ((const int32_t *)cBuf)[idx];
                if ((int64_t)got != expected) {
                    fprintf(stderr, "EXACT_MISMATCH dtype=%s (%u,%u) got=%d expected=%lld\n",
                            dt->name, r, c, got, (long long)expected);
                    return false;
                }
            } else {
                const double got = read_out_elem(dt, cBuf, idx);
                if (got != (double)expected) {
                    fprintf(stderr, "EXACT_MISMATCH dtype=%s (%u,%u) got=%.6f expected=%lld\n",
                            dt->name, r, c, got, (long long)expected);
                    return false;
                }
            }
        }
    }
    return true;
}

static void fill_random_inputs(const GemmDtype *dt, void *aBuf, void *bBuf,
                               uint32_t M, uint32_t N, uint32_t K,
                               uint32_t pitchA, uint32_t pitchB) {
    uint64_t rng = UINT64_C(0x9e3779b97f4a7c15) ^ ((uint64_t)dt->id << 40) ^ M;
    for (uint32_t r = 0; r < M; ++r)
        for (uint32_t k = 0; k < K; ++k) {
            const double u = (double)(xorshift64(&rng) & 0xffffu) / 65535.0 - 0.5;
            write_elem(dt, aBuf, (size_t)r * pitchA + k, (float)u);
        }
    for (uint32_t k = 0; k < K; ++k)
        for (uint32_t c = 0; c < N; ++c) {
            const double u = (double)(xorshift64(&rng) & 0xffffu) / 65535.0 - 0.5;
            write_elem(dt, bBuf, (size_t)k * pitchB + c, (float)u);
        }
}

static bool verify_random_output(const GemmDtype *dt, const void *aBuf, const void *bBuf, const void *cBuf,
                                 uint32_t M, uint32_t N, uint32_t K,
                                 uint32_t pitchA, uint32_t pitchB, uint32_t pitchC) {
    const double eps = (dt->id == DTYPE_F16_F16) ? ldexp(1.0, -10) :
                       (dt->id == DTYPE_BF16_BF16) ? ldexp(1.0, -7) : ldexp(1.0, -20);
    const double tol = (double)K * eps;
    uint64_t rng = UINT64_C(0x243f6a8885a308d3) ^ K;
    const uint32_t samples = (M <= 512u && N <= 512u) ? 4096u : 256u;
    double maxDiff = 0.0;
    for (uint32_t s = 0; s < samples; ++s) {
        const uint32_t r = (uint32_t)(xorshift64(&rng) % M);
        const uint32_t c = (uint32_t)(xorshift64(&rng) % N);
        double ref = 0.0;
        for (uint32_t k = 0; k < K; ++k)
            ref += read_in_elem(dt, aBuf, (size_t)r * pitchA + k) *
                   read_in_elem(dt, bBuf, (size_t)k * pitchB + c);
        const double got = read_out_elem(dt, cBuf, (size_t)r * pitchC + c);
        const double diff = fabs(got - ref);
        maxDiff = fmax(maxDiff, diff);
        const double limit = fmax(1.0, fabs(ref)) * tol;
        if (!(diff <= limit)) {
            fprintf(stderr, "RANDOM_MISMATCH dtype=%s (%u,%u) got=%.6f ref=%.6f diff=%.6g limit=%.6g\n",
                    dt->name, r, c, got, ref, diff, limit);
            return false;
        }
    }
    printf("random PASS dtype=%s samples=%u max_abs_error=%.8g\n", dt->name, samples, maxDiff);
    return true;
}

static bool verify_c_guards(const GemmDtype *dt, const void *cBuf, uint32_t M, uint32_t N,
                            uint32_t pitchC, size_t viewOffset, size_t tailGuard,
                            size_t backingBytes) {
    const uint8_t *bytes = (const uint8_t *)cBuf;
    for (size_t i = 0; i < viewOffset; ++i) {
        if (bytes[i] != 0xCDu) {
            fprintf(stderr, "GUARD_MISMATCH dtype=%s leading offset byte %zu\n", dt->name, i);
            return false;
        }
    }
    const size_t rowBytes = (size_t)pitchC * dt->outBytes;
    for (uint32_t r = 0; r < M; ++r) {
        const uint8_t *row = bytes + viewOffset + (size_t)r * rowBytes;
        for (size_t b = (size_t)N * dt->outBytes; b < rowBytes; ++b) {
            if (row[b] != 0xCDu) {
                fprintf(stderr, "GUARD_MISMATCH dtype=%s row %u padding byte %zu\n", dt->name, r, b);
                return false;
            }
        }
    }
    const size_t span = ((size_t)(M - 1u) * pitchC + N) * dt->outBytes;
    const size_t end = viewOffset + span;
    if (end + tailGuard > backingBytes) return false;
    for (size_t i = end; i < end + tailGuard; ++i) {
        if (bytes[i] != 0xCDu) {
            fprintf(stderr, "GUARD_MISMATCH dtype=%s trailing byte %zu\n", dt->name, i - end);
            return false;
        }
    }
    return true;
}

API_AVAILABLE(macos(26.0))
static id<MTLComputePipelineState> _Nullable compile_gemm_pipeline(
    id<MTL4Compiler> compiler, const GemmVariant *v, const GemmDtype *dt, NSError **errorOut) {
    MTL4LibraryDescriptor *libDesc = [MTL4LibraryDescriptor new];
    libDesc.options = [MTLCompileOptions new];
    libDesc.options.languageVersion = MTLLanguageVersion4_0;
    libDesc.source = [NSString stringWithFormat:
        @"#include <metal_tensor>\n"
        "#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>\n"
        "using namespace metal;\n"
        "using namespace mpp;\n"
        "kernel void gemm_f1(tensor<device %s, dextents<int, 2>> a [[buffer(0)]],\n"
        "                    tensor<device %s, dextents<int, 2>> b [[buffer(1)]],\n"
        "                    tensor<device %s, dextents<int, 2>> c [[buffer(2)]],\n"
        "                    uint2 group [[threadgroup_position_in_grid]]) {\n"
        "    constexpr auto desc = tensor_ops::matmul2d_descriptor(%u, %u, 0);\n"
        "    tensor_ops::matmul2d<desc, execution_simdgroups<%u>> op;\n"
        "    auto left = a.slice(0, group.y * %u);\n"
        "    auto right = b.slice(group.x * %u, 0);\n"
        "    auto result = c.slice(group.x * %u, group.y * %u);\n"
        "    op.run(left, right, result);\n"
        "}\n",
        dt->mslIn, dt->mslIn, dt->mslOut,
        v->tileM, v->tileN, v->simdgroups,
        v->tileM, v->tileN, v->tileN, v->tileM];
    id<MTLLibrary> lib = [compiler newLibraryWithDescriptor:libDesc error:errorOut];
    if (!lib) return nil;
    MTL4LibraryFunctionDescriptor *fn = [MTL4LibraryFunctionDescriptor new];
    fn.library = lib;
    fn.name = @"gemm_f1";
    MTL4ComputePipelineDescriptor *pipeDesc = [MTL4ComputePipelineDescriptor new];
    pipeDesc.computeFunctionDescriptor = fn;
    return [compiler newComputePipelineStateWithDescriptor:pipeDesc compilerTaskOptions:nil error:errorOut];
}

API_AVAILABLE(macos(26.0))
static id<MTLTensor> make_tensor_view(id<MTLBuffer> buf, NSInteger dataType,
                                      uint32_t dim0, uint32_t dim1,
                                      uint32_t pitch, NSUInteger offsetBytes) {
    const NSInteger shape[] = { (NSInteger)dim0, (NSInteger)dim1 };
    const NSInteger strides[] = { 1, (NSInteger)pitch };
    MTLTensorDescriptor *desc = [MTLTensorDescriptor new];
    desc.usage = MTLTensorUsageCompute;
    desc.dataType = (MTLTensorDataType)dataType;
    desc.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shape];
    desc.strides = [[MTLTensorExtents alloc] initWithRank:2 values:strides];
    NSError *err = nil;
    id<MTLTensor> tensor = [buf newTensorWithDescriptor:desc offset:offsetBytes error:&err];
    if (!tensor) failf(err ? err.localizedDescription.UTF8String : "newTensorWithDescriptor failed");
    return tensor;
}

API_AVAILABLE(macos(26.0))
static const char *pipeline_path_label(id<MTLComputePipelineState> pipeline, const GemmVariant *v) {
    if ([pipeline respondsToSelector:@selector(rdna4MatmulPath)]) {
        NSString *p = [(id)pipeline rdna4MatmulPath];
        if (p.length) return p.UTF8String;
    }
    if (v->tileM == 16 && v->tileN == 16 && v->simdgroups == 1 && pipeline.threadExecutionWidth == 32)
        return "v010";
    return "canon";
}

API_AVAILABLE(macos(26.0))
static const char *command_queue_label(id<MTL4CommandBuffer> cmd, id<MTL4CommandQueue> queue) {
    if ([cmd respondsToSelector:@selector(rdna4LastQueueFamily)]) {
        NSString *q = [(id)cmd rdna4LastQueueFamily];
        if (q.length) return q.UTF8String;
    }
    if ([queue respondsToSelector:@selector(rdna4LastSubmittedQueue)]) {
        NSString *q = [(id)queue rdna4LastSubmittedQueue];
        if (q.length) return q.UTF8String;
    }
    return "gfx";
}

API_AVAILABLE(macos(26.0))
static void submit_and_wait(id<MTL4CommandQueue> queue, id<MTL4CommandBuffer> cmd,
                            id<MTLSharedEvent> event, uint64_t *eventVal,
                            double *feedbackSecOut) {
    id<MTL4CommandBuffer> cmds[] = { cmd };
    if (feedbackSecOut) {
        *feedbackSecOut = 0.0;
        MTL4CommitOptions *opts = [MTL4CommitOptions new];
        dispatch_semaphore_t fbDone = dispatch_semaphore_create(0);
        __block double fbSec = 0.0;
        [opts addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
            if (feedback && !feedback.error && feedback.GPUEndTime > feedback.GPUStartTime)
                fbSec = feedback.GPUEndTime - feedback.GPUStartTime;
            dispatch_semaphore_signal(fbDone);
        }];
        [queue commit:cmds count:1 options:opts];
        [queue signalEvent:event value:++(*eventVal)];
        require_ok([event waitUntilSignaledValue:*eventVal timeoutMS:30000], "event wait timed out");
        require_ok(dispatch_semaphore_wait(fbDone, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
                   "commit feedback wait timed out");
        *feedbackSecOut = fbSec;
    } else {
        [queue commit:cmds count:1];
        [queue signalEvent:event value:++(*eventVal)];
        require_ok([event waitUntilSignaledValue:*eventVal timeoutMS:30000], "event wait timed out");
    }
}

API_AVAILABLE(macos(26.0))
static void check_rejection(id<MTL4CommandQueue> queue, id<MTL4CommandAllocator> allocator,
                            id<MTL4CommandBuffer> cmd, id<MTLComputePipelineState> pipeline,
                            id<MTL4ArgumentTable> table, MTLSize grid, MTLSize local, const char *input) {
    [cmd beginCommandBufferWithAllocator:allocator];
    id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    require_ok(enc != nil, "missing mismatch encoder");
    [enc setComputePipelineState:pipeline];
    [enc setArgumentTable:table];
    [enc dispatchThreadgroups:grid threadsPerThreadgroup:local];
    [enc endEncoding];
    [cmd endCommandBuffer];
    require_ok([(id)cmd gmLastWmmaDispatchCount] == 0, "invalid GEMM reached WMMA");

    __block NSError *error = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    MTL4CommitOptions *opts = [MTL4CommitOptions new];
    [opts addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        error = feedback.error;
        dispatch_semaphore_signal(done);
    }];
    id<MTL4CommandBuffer> cmds[] = {cmd};
    [queue commit:cmds count:1 options:opts];
    require_ok(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
               "mismatch feedback timed out");
    require_ok(error.code == 5, "expected a Metal 4 binding or grid validation error");
    printf("rejected %s wmma=0 code=%ld %s\n", input, (long)error.code, error.localizedDescription.UTF8String);
    [allocator reset];
}

// Mixed render -> compute GEMM -> render ordering test within one MTL4CommandBuffer.
// Proves cross-queue timeline waits prevent stale reads across GFX -> MEC -> GFX transitions.
API_AVAILABLE(macos(26.0))
static void run_mixed_ordering_test(id<MTLDevice> device, id<MTL4Compiler> compiler,
                                    id<MTL4CommandQueue> queue, id<MTL4CommandAllocator> allocator,
                                    id<MTL4CommandBuffer> cmd, id<MTLSharedEvent> event, uint64_t *eventVal) {
    NSError *err = nil;
    id<MTLComputePipelineState> gemmPipe = compile_gemm_pipeline(compiler, &kVariants[0], &kDtypes[0], &err);
    require_ok(gemmPipe != nil, err ? err.localizedDescription.UTF8String : "mixed GEMM pipeline failed");

    MTL4LibraryDescriptor *rLibDesc = [MTL4LibraryDescriptor new];
    rLibDesc.source =
        @"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "vertex float4 vs_full(uint vid [[vertex_id]]) {\n"
        "    const float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };\n"
        "    return float4(p[vid], 0, 1);\n"
        "}\n"
        "fragment float4 fs_mark() { return float4(0.25, 0.5, 0.75, 1.0); }\n"
        "fragment float fs_read_gemm(float4 pos [[position]],\n"
        "                            texture2d<float> mark [[texture(0)]],\n"
        "                            device const float *gemmOut [[buffer(0)]]) {\n"
        "    float4 m = mark.read(uint2(0, 0));\n"
        "    bool markOk = fabs(m.r - 0.25) < 0.02 && fabs(m.g - 0.5) < 0.02 && fabs(m.b - 0.75) < 0.02;\n"
        "    uint x = min(uint(pos.x), 15u), y = min(uint(pos.y), 15u);\n"
        "    return markOk ? (gemmOut[y * 16u + x] + 100.0) : -1.0;\n"
        "}\n";
    id<MTLLibrary> rLib = [compiler newLibraryWithDescriptor:rLibDesc error:&err];
    require_ok(rLib != nil, err ? err.localizedDescription.UTF8String : "mixed render library failed");

    MTL4LibraryFunctionDescriptor *vsFn = [MTL4LibraryFunctionDescriptor new];
    vsFn.library = rLib; vsFn.name = @"vs_full";
    MTL4LibraryFunctionDescriptor *fsMark = [MTL4LibraryFunctionDescriptor new];
    fsMark.library = rLib; fsMark.name = @"fs_mark";
    MTL4LibraryFunctionDescriptor *fsRead = [MTL4LibraryFunctionDescriptor new];
    fsRead.library = rLib; fsRead.name = @"fs_read_gemm";

    MTL4RenderPipelineDescriptor *rp1Desc = [MTL4RenderPipelineDescriptor new];
    rp1Desc.vertexFunctionDescriptor = vsFn;
    rp1Desc.fragmentFunctionDescriptor = fsMark;
    rp1Desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> rp1 = [compiler newRenderPipelineStateWithDescriptor:rp1Desc compilerTaskOptions:nil error:&err];
    require_ok(rp1 != nil, err ? err.localizedDescription.UTF8String : "mixed rp1 failed");

    MTL4RenderPipelineDescriptor *rp2Desc = [MTL4RenderPipelineDescriptor new];
    rp2Desc.vertexFunctionDescriptor = vsFn;
    rp2Desc.fragmentFunctionDescriptor = fsRead;
    rp2Desc.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
    id<MTLRenderPipelineState> rp2 = [compiler newRenderPipelineStateWithDescriptor:rp2Desc compilerTaskOptions:nil error:&err];
    require_ok(rp2 != nil, err ? err.localizedDescription.UTF8String : "mixed rp2 failed");

    MTLTextureDescriptor *rt1Desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:4 height:4 mipmapped:NO];
    rt1Desc.storageMode = MTLStorageModePrivate;
    rt1Desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt1 = [device newTextureWithDescriptor:rt1Desc];

    MTLTextureDescriptor *rt2Desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
        width:16 height:16 mipmapped:NO];
    rt2Desc.storageMode = MTLStorageModeShared;
    rt2Desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> rt2 = [device newTextureWithDescriptor:rt2Desc];
    require_ok(rt1 && rt2, "mixed render target creation failed");

    enum { dim = 16 };
    const size_t inBytes = dim * dim * sizeof(uint16_t);
    const size_t outBytes = dim * dim * sizeof(float);
    id<MTLBuffer> stgA = [device newBufferWithLength:inBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> stgB = [device newBufferWithLength:inBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> stgPoison = [device newBufferWithLength:outBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> devA = [device newBufferWithLength:inBytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> devB = [device newBufferWithLength:inBytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> devC = [device newBufferWithLength:outBytes options:MTLResourceStorageModePrivate];
    require_ok(stgA && stgB && stgPoison && devA && devB && devC, "mixed buffer creation failed");

    for (uint32_t i = 0; i < dim * dim; ++i) ((float *)stgPoison.contents)[i] = -987.0f;
    id<MTLTensor> tA = make_tensor_view(devA, MTLTensorDataTypeFloat16, dim, dim, dim, 0);
    id<MTLTensor> tB = make_tensor_view(devB, MTLTensorDataTypeFloat16, dim, dim, dim, 0);
    id<MTLTensor> tC = make_tensor_view(devC, MTLTensorDataTypeFloat32, dim, dim, dim, 0);

    MTL4ArgumentTableDescriptor *cTabDesc = [MTL4ArgumentTableDescriptor new];
    cTabDesc.maxBufferBindCount = 3;
    id<MTL4ArgumentTable> cTab = [device newArgumentTableWithDescriptor:cTabDesc error:&err];
    require_ok(cTab != nil, "mixed compute arg table failed");
    [cTab setResource:tA.gpuResourceID atBufferIndex:0];
    [cTab setResource:tB.gpuResourceID atBufferIndex:1];
    [cTab setResource:tC.gpuResourceID atBufferIndex:2];

    MTL4ArgumentTableDescriptor *fTabDesc = [MTL4ArgumentTableDescriptor new];
    fTabDesc.maxBufferBindCount = 1;
    fTabDesc.maxTextureBindCount = 1;
    id<MTL4ArgumentTable> fTab = [device newArgumentTableWithDescriptor:fTabDesc error:&err];
    require_ok(fTab != nil, "mixed fragment arg table failed");
    [fTab setAddress:devC.gpuAddress atIndex:0];
    [fTab setTexture:rt1.gpuResourceID atIndex:0];

    NSUInteger lastSegs = 0;
    const char *lastQueue = "gfx";
    for (uint32_t iter = 0; iter < 16u; ++iter) {
        // Vary inputs each iteration so stale memory from an earlier iteration cannot accidentally match.
        const int bias = (int)(iter % 3u) - 1;
        for (uint32_t r = 0; r < dim; ++r) {
            for (uint32_t k = 0; k < dim; ++k) {
                const int av = ((int)((r + 3u * k + iter) % 3u) - 1) + bias;
                const int bv = (int)((k + 5u * r) % 3u) - 1;
                ((uint16_t *)stgA.contents)[r * dim + k] = f32_to_f16((float)av);
                ((uint16_t *)stgB.contents)[r * dim + k] = f32_to_f16((float)bv);
            }
        }
        // Stage inputs and poison devC before the mixed command buffer.
        [cmd beginCommandBufferWithAllocator:allocator];
        id<MTL4ComputeCommandEncoder> stage = [cmd computeCommandEncoder];
        [stage copyFromBuffer:stgA sourceOffset:0 toBuffer:devA destinationOffset:0 size:inBytes];
        [stage copyFromBuffer:stgB sourceOffset:0 toBuffer:devB destinationOffset:0 size:inBytes];
        [stage copyFromBuffer:stgPoison sourceOffset:0 toBuffer:devC destinationOffset:0 size:outBytes];
        [stage endEncoding];
        [cmd endCommandBuffer];
        submit_and_wait(queue, cmd, event, eventVal, NULL);
        [allocator reset];

        // Single command buffer: Render (GFX) -> Compute GEMM (MEC) -> Render reading GEMM output (GFX).
        MTL4RenderPassDescriptor *p1 = [MTL4RenderPassDescriptor new];
        p1.colorAttachments[0].texture = rt1;
        p1.colorAttachments[0].loadAction = MTLLoadActionClear;
        p1.colorAttachments[0].storeAction = MTLStoreActionStore;
        p1.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        MTL4RenderPassDescriptor *p2 = [MTL4RenderPassDescriptor new];
        p2.colorAttachments[0].texture = rt2;
        p2.colorAttachments[0].loadAction = MTLLoadActionClear;
        p2.colorAttachments[0].storeAction = MTLStoreActionStore;
        p2.colorAttachments[0].clearColor = MTLClearColorMake(-500, 0, 0, 1);

        [cmd beginCommandBufferWithAllocator:allocator];
        id<MTL4RenderCommandEncoder> r1 = [cmd renderCommandEncoderWithDescriptor:p1];
        require_ok(r1 != nil, "mixed r1 encoder failed");
        [r1 setRenderPipelineState:rp1];
        [r1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [r1 endEncoding];

        id<MTL4ComputeCommandEncoder> comp = [cmd computeCommandEncoder];
        require_ok(comp != nil, "mixed compute encoder failed");
        [comp setComputePipelineState:gemmPipe];
        [comp setArgumentTable:cTab];
        [comp dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [comp endEncoding];

        id<MTL4RenderCommandEncoder> r2 = [cmd renderCommandEncoderWithDescriptor:p2];
        require_ok(r2 != nil, "mixed r2 encoder failed");
        [r2 setRenderPipelineState:rp2];
        [r2 setArgumentTable:fTab atStages:MTLRenderStageFragment];
        [r2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [r2 endEncoding];
        [cmd endCommandBuffer];

        submit_and_wait(queue, cmd, event, eventVal, NULL);
        lastQueue = command_queue_label(cmd, queue);
        if ([cmd respondsToSelector:@selector(rdna4LastSegmentCount)])
            lastSegs = [(id)cmd rdna4LastSegmentCount];
        [allocator reset];

        float pixels[dim * dim] = {0};
        [rt2 getBytes:pixels bytesPerRow:dim * sizeof(float) fromRegion:MTLRegionMake2D(0, 0, dim, dim) mipmapLevel:0];
        for (uint32_t y = 0; y < dim; ++y) {
            for (uint32_t x = 0; x < dim; ++x) {
                double expected = 0.0;
                for (uint32_t k = 0; k < dim; ++k) {
                    const double av = (double)f16_to_f32(((const uint16_t *)stgA.contents)[y * dim + k]);
                    const double bv = (double)f16_to_f32(((const uint16_t *)stgB.contents)[k * dim + x]);
                    expected += av * bv;
                }
                const float want = (float)(expected + 100.0);
                if (pixels[y * dim + x] != want) {
                    fprintf(stderr, "MIXED_MISMATCH iter=%u (%u,%u) got=%.3f want=%.3f\n",
                            iter, x, y, pixels[y * dim + x], want);
                    failf("mixed render->compute->render ordering mismatch");
                }
            }
        }
    }
    printf("mixed_render_compute_render 16 16 16 f16 iters=16 exact=PASS segs=%lu queue=%s\n",
           (unsigned long)lastSegs, lastQueue);
}

static bool filter_matches(const char *filter, const char *name) {
    if (!filter || !filter[0]) return true;
    const size_t nlen = strlen(name);
    const char *p = filter;
    while (*p) {
        const char *comma = strchr(p, ',');
        const size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len == nlen && strncmp(p, name, len) == 0) return true;
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [--system|--reference|--bundle PATH|--check-bundle PATH] [--variant LIST] [--dtype LIST] [--size LIST] [--mixed] [--no-random] [--sliced]\n"
        "  --check-bundle PATH resolves PATH, loads the bundle, and verifies GarnetDevice and Metal 4 selectors (no GPU work)\n"
        "  --check-mismatch verifies tensor shape and grid rejection with a native --bundle before GEMM\n"
        "  --sliced runs tensors as offset views with padded row strides and guard bytes\n"
        "  Variants: 16x16_1,32x32_1,64x64_4,128x64_4,128x64_8,128x128_4,128x128_8\n"
        "  Dtypes:   f16,bf16,i8,u8,f16_f16,bf16_bf16 (e4m3/e5m2 deferred: no FP8 MTLTensorDataType in macOS SDK)\n"
        "  Sizes:    512x8,2048,4096,ragged (67x131x95, explicit only)\n",
        prog);
}

int main(int argc, const char **argv) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            check_mtl_data_type_abi();
            setvbuf(stdout, NULL, _IONBF, 0);
            const char *bundlePath = NULL;
            const char *variantFilter = NULL;
            const char *dtypeFilter = NULL;
            const char *sizeFilter = NULL;
            bool reference = false;
            bool runMixed = false;
            bool explicitGemm = false;
            bool runRandom = true;
            bool checkBundleOnly = false;
            bool checkMismatch = false;
            bool sliced = false;

            for (int i = 1; i < argc; ++i) {
                if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
                    print_usage(argv[0]);
                    return 0;
                } else if (strcmp(argv[i], "--system") == 0) {
                    bundlePath = NULL; reference = false;
                } else if (strcmp(argv[i], "--reference") == 0) {
                    bundlePath = NULL; reference = true;
                } else if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) {
                    bundlePath = argv[++i];
                } else if (strcmp(argv[i], "--check-bundle") == 0 && i + 1 < argc) {
                    bundlePath = argv[++i];
                    checkBundleOnly = true;
                } else if (strcmp(argv[i], "--variant") == 0 && i + 1 < argc) {
                    variantFilter = argv[++i]; explicitGemm = true;
                } else if (strcmp(argv[i], "--dtype") == 0 && i + 1 < argc) {
                    dtypeFilter = argv[++i]; explicitGemm = true;
                } else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
                    sizeFilter = argv[++i]; explicitGemm = true;
                } else if (strcmp(argv[i], "--mixed") == 0) {
                    runMixed = true;
                } else if (strcmp(argv[i], "--no-random") == 0) {
                    runRandom = false;
                } else if (strcmp(argv[i], "--check-mismatch") == 0) {
                    checkMismatch = true;
                    explicitGemm = true;
                } else if (strcmp(argv[i], "--sliced") == 0) {
                    sliced = true;
                } else {
                    print_usage(argv[0]);
                    return 2;
                }
            }

            if (checkMismatch && (!bundlePath || reference || checkBundleOnly)) {
                print_usage(argv[0]);
                return 2;
            }
            if (checkBundleOnly) {
                Class cls = load_garnet_device_class(bundlePath);
                require_ok([cls instancesRespondToSelector:@selector(supportsFamily:)],
                           "GarnetDevice supportsFamily: selector missing");
                require_ok([cls instancesRespondToSelector:@selector(newCompilerWithDescriptor:error:)],
                           "Metal 4 newCompilerWithDescriptor:error: selector missing");
                require_ok([cls instancesRespondToSelector:@selector(newMTL4CommandQueue)],
                           "Metal 4 newMTL4CommandQueue selector missing");
                require_ok([cls instancesRespondToSelector:@selector(newCommandAllocator)],
                           "Metal 4 newCommandAllocator selector missing");
                require_ok([cls instancesRespondToSelector:@selector(newCommandBuffer)],
                           "Metal 4 newCommandBuffer selector missing");
                require_ok([cls instancesRespondToSelector:@selector(newSharedEvent)],
                           "Metal 4 newSharedEvent selector missing");
                require_ok([cls instancesRespondToSelector:@selector(newCounterHeapWithDescriptor:error:)],
                           "Metal 4 newCounterHeapWithDescriptor:error: selector missing");
                require_ok([cls instancesRespondToSelector:@selector(newArgumentTableWithDescriptor:error:)],
                           "Metal 4 newArgumentTableWithDescriptor:error: selector missing");
                puts("METAL4_GEMM_BUNDLE_PASS");
                return 0;
            }

            if (dtypeFilter && (filter_matches(dtypeFilter, "e4m3") ||
                                filter_matches(dtypeFilter, "e5m2") ||
                                filter_matches(dtypeFilter, "fp8"))) {
                printf("NOTE: Metal FP8 (e4m3/e5m2) is deferred: macOS 26 SDK MTLTensor.h exposes no FP8 MTLTensorDataType.\n");
            }

            setenv("GARNET_METAL4", "1", 1);
            if (geteuid() == 0 && (getenv("GARNET_ALLOW") || getenv("RDNA4M_ALLOW")))
                setenv("GARNET_TEST_INPROC", "1", 0);

            id<MTLDevice> device = nil;
            if (bundlePath) {
                Class cls = load_garnet_device_class(bundlePath);
                device = create_garnet_device(cls);
            } else {
                device = MTLCreateSystemDefaultDevice();
            }
            require_ok(device != nil, "failed to acquire MTLDevice");
            require_ok([device supportsFamily:MTLGPUFamilyMetal4], "device lacks MTLGPUFamilyMetal4");
            if (!reference)
                require_ok(![device supportsFamily:MTLGPUFamilyApple1], "discrete Garnet device must not advertise Apple1");

            NSError *err = nil;
            id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&err];
            id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
            id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
            id<MTL4CommandBuffer> cmd = [device newCommandBuffer];
            id<MTLSharedEvent> event = [device newSharedEvent];
            require_ok(compiler && queue && allocator && cmd && event, "Metal 4 object creation failed");
            if (checkMismatch)
                require_ok([cmd respondsToSelector:@selector(gmLastWmmaDispatchCount)], "native WMMA counter unavailable");

            MTL4CounterHeapDescriptor *chDesc = [MTL4CounterHeapDescriptor new];
            chDesc.type = MTL4CounterHeapTypeTimestamp;
            chDesc.count = 2;
            id<MTL4CounterHeap> counters = [device newCounterHeapWithDescriptor:chDesc error:&err];
            const uint64_t tsFreq = [device respondsToSelector:@selector(queryTimestampFrequency)]
                ? [device queryTimestampFrequency] : 0u;

            uint64_t eventVal = 0;
            if (runMixed) {
                run_mixed_ordering_test(device, compiler, queue, allocator, cmd, event, &eventVal);
                if (!explicitGemm) return 0;
            }

            MTL4ArgumentTableDescriptor *tabDesc = [MTL4ArgumentTableDescriptor new];
            tabDesc.maxBufferBindCount = 3;
            id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:tabDesc error:&err];
            require_ok(table != nil, "argument table creation failed");

            bool anyFail = false;
            bool ranGemm = false;
            bool full4096Checked[sizeof(kDtypes) / sizeof(kDtypes[0])] = { false };
            bool randomChecked[sizeof(kDtypes) / sizeof(kDtypes[0])] = { false };
            bool checkedTensorRejection = false;

            for (size_t di = 0; di < sizeof(kDtypes) / sizeof(kDtypes[0]); ++di) {
                const GemmDtype *dt = &kDtypes[di];
                if (!filter_matches(dtypeFilter, dt->name)) continue;

                for (size_t vi = 0; vi < sizeof(kVariants) / sizeof(kVariants[0]); ++vi) {
                    const GemmVariant *v = &kVariants[vi];
                    if (!filter_matches(variantFilter, v->name)) continue;

                    NSError *compErr = nil;
                    id<MTLComputePipelineState> pipeline = compile_gemm_pipeline(compiler, v, dt, &compErr);
                    if (!pipeline) {
                        fprintf(stderr, "SKIP %s dtype=%s compile/pipeline error: %s\n",
                                v->name, dt->name, compErr ? compErr.localizedDescription.UTF8String : "unknown");
                        continue;
                    }
                    const char *pathLabel = pipeline_path_label(pipeline, v);

                    for (size_t si = 0; si < sizeof(kSizes) / sizeof(kSizes[0]); ++si) {
                        const GemmSize *sz = &kSizes[si];
                        if (!sizeFilter && sz->K % 16u) continue;
                        if (!filter_matches(sizeFilter, sz->name)) continue;
                        ranGemm = true;

                        @autoreleasepool {
                            const uint32_t pad = sliced ? 16u : 0u;
                            const uint32_t pitchA = sz->K + pad;
                            const uint32_t pitchB = sz->N + pad;
                            const uint32_t pitchC = sz->N + pad;
                            const size_t viewOffset = sliced ? 256u : 0u;
                            const size_t tailGuard = sliced ? 256u : 0u;
                            const size_t aBytes = viewOffset +
                                ((size_t)(sz->M - 1u) * pitchA + sz->K) * dt->inBytes + tailGuard;
                            const size_t bBytes = viewOffset +
                                ((size_t)(sz->K - 1u) * pitchB + sz->N) * dt->inBytes + tailGuard;
                            const size_t cBytes = viewOffset +
                                ((size_t)(sz->M - 1u) * pitchC + sz->N) * dt->outBytes + tailGuard;

                            id<MTLBuffer> stgA = [device newBufferWithLength:aBytes options:MTLResourceStorageModeShared];
                            id<MTLBuffer> stgB = [device newBufferWithLength:bBytes options:MTLResourceStorageModeShared];
                            id<MTLBuffer> stgC = [device newBufferWithLength:cBytes options:MTLResourceStorageModeShared];
                            id<MTLBuffer> devA = [device newBufferWithLength:aBytes options:MTLResourceStorageModePrivate];
                            id<MTLBuffer> devB = [device newBufferWithLength:bBytes options:MTLResourceStorageModePrivate];
                            id<MTLBuffer> devC = [device newBufferWithLength:cBytes options:MTLResourceStorageModePrivate];
                            require_ok(stgA && stgB && stgC && devA && devB && devC, "GEMM buffer allocation failed");
                            memset(stgA.contents, sliced ? 0xCD : 0, aBytes);
                            memset(stgB.contents, sliced ? 0xCD : 0, bBytes);
                            memset(stgC.contents, sliced ? 0xCD : 0, cBytes);
                            uint8_t *aView = (uint8_t *)stgA.contents + viewOffset;
                            uint8_t *bView = (uint8_t *)stgB.contents + viewOffset;
                            const uint8_t *cView = (const uint8_t *)stgC.contents + viewOffset;

                            id<MTLTensor> tA = make_tensor_view(devA, dt->inType, sz->K, sz->M, pitchA, viewOffset);
                            id<MTLTensor> tB = make_tensor_view(devB, dt->inType, sz->N, sz->K, pitchB, viewOffset);
                            id<MTLTensor> tC = make_tensor_view(devC, dt->outType, sz->N, sz->M, pitchC, viewOffset);
                            [table setResource:tA.gpuResourceID atBufferIndex:0];
                            [table setResource:tB.gpuResourceID atBufferIndex:1];
                            [table setResource:tC.gpuResourceID atBufferIndex:2];

                            const MTLSize grid = MTLSizeMake((sz->N + v->tileN - 1u) / v->tileN,
                                                             (sz->M + v->tileM - 1u) / v->tileM, 1);
                            const MTLSize local = MTLSizeMake(32u * v->simdgroups, 1, 1);

                            if (checkMismatch) {
                                require_ok(!strcmp(pathLabel, "mpp_wmma_gfx12"), "expected native WMMA pipeline");
                                if (!checkedTensorRejection) {
                                    checkedTensorRejection = true;
                                    MTLTensorDescriptor *oob = [MTLTensorDescriptor new];
                                    oob.usage = MTLTensorUsageCompute;
                                    oob.dataType = (MTLTensorDataType)dt->outType;
                                    const NSInteger oobShape[] = { (NSInteger)sz->N, (NSInteger)(sz->M + 4u) };
                                    const NSInteger oobStrides[] = { 1, (NSInteger)pitchC };
                                    oob.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:oobShape];
                                    oob.strides = [[MTLTensorExtents alloc] initWithRank:2 values:oobStrides];
                                    NSError *descErr = nil;
                                    id bad = [devC newTensorWithDescriptor:oob offset:viewOffset error:&descErr];
                                    require_ok(bad == nil && descErr != nil,
                                               "tensor view exceeding backing buffer must be rejected");
                                    MTLTensorDescriptor *badStride = [MTLTensorDescriptor new];
                                    badStride.usage = MTLTensorUsageCompute;
                                    badStride.dataType = (MTLTensorDataType)dt->outType;
                                    const NSInteger goodShape[] = { (NSInteger)sz->N, (NSInteger)sz->M };
                                    const NSInteger badStrides[] = { 2, (NSInteger)pitchC };
                                    badStride.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:goodShape];
                                    badStride.strides = [[MTLTensorExtents alloc] initWithRank:2 values:badStrides];
                                    descErr = nil;
                                    bad = [devC newTensorWithDescriptor:badStride offset:viewOffset error:&descErr];
                                    require_ok(bad == nil && descErr != nil,
                                               "non-contiguous innermost tensor stride must be rejected");
                                    printf("rejected tensor descriptor oob+stride\n");
                                }
                                id<MTLTensor> shortB = make_tensor_view(devB, dt->inType, sz->N, sz->K - 1,
                                                                        pitchB, viewOffset);
                                [table setResource:shortB.gpuResourceID atBufferIndex:1];
                                check_rejection(queue, allocator, cmd, pipeline, table, grid, local, "K mismatch");
                                [table setResource:tB.gpuResourceID atBufferIndex:1];
                                check_rejection(queue, allocator, cmd, pipeline, table,
                                                MTLSizeMake(grid.width + 1, grid.height, 1), local, "grid mismatch");
                            }

                            // Stage exact integer-valued inputs into Private VRAM and run one exact verification pass.
                            fill_exact_inputs(dt, aView, bView, sz->M, sz->N, sz->K, pitchA, pitchB);
                            [cmd beginCommandBufferWithAllocator:allocator];
                            id<MTL4ComputeCommandEncoder> stage = [cmd computeCommandEncoder];
                            [stage copyFromBuffer:stgA sourceOffset:0 toBuffer:devA destinationOffset:0 size:aBytes];
                            [stage copyFromBuffer:stgB sourceOffset:0 toBuffer:devB destinationOffset:0 size:bBytes];
                            [stage copyFromBuffer:stgC sourceOffset:0 toBuffer:devC destinationOffset:0 size:cBytes];
                            [stage endEncoding];
                            [cmd endCommandBuffer];
                            submit_and_wait(queue, cmd, event, &eventVal, NULL);
                            [allocator reset];

                            [cmd beginCommandBufferWithAllocator:allocator];
                            id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
                            [enc setComputePipelineState:pipeline];
                            [enc setArgumentTable:table];
                            [enc dispatchThreadgroups:grid threadsPerThreadgroup:local];
                            [enc barrierAfterEncoderStages:MTLStageDispatch
                                       beforeEncoderStages:MTLStageBlit
                                         visibilityOptions:MTL4VisibilityOptionDevice];
                            [enc copyFromBuffer:devC sourceOffset:0 toBuffer:stgC destinationOffset:0 size:cBytes];
                            [enc endEncoding];
                            [cmd endCommandBuffer];
                            submit_and_wait(queue, cmd, event, &eventVal, NULL);
                            [allocator reset];

                            bool exactOk = true;
                            if (sz->M < 4096u || !full4096Checked[di]) {
                                exactOk = verify_exact_output(dt, cView, sz->M, sz->N, sz->K, pitchC);
                                if (exactOk && sliced)
                                    exactOk = verify_c_guards(dt, stgC.contents, sz->M, sz->N,
                                                              pitchC, viewOffset, tailGuard, cBytes);
                                if (sz->M == 4096u) full4096Checked[di] = true;
                            } else {
                                // Spot-check 256 cells on subsequent 4096 variants of the same dtype.
                                for (uint32_t p = 0; p < 256u && exactOk; ++p) {
                                    const uint32_t r = (p * 157u) % sz->M;
                                    const uint32_t c = (p * 263u) % sz->N;
                                    const int64_t want = exact_ref_cell(dt, r, c, sz->K);
                                    const double got = read_out_elem(dt, cView, (size_t)r * pitchC + c);
                                    if (got != (double)want) exactOk = false;
                                }
                                if (exactOk && sliced)
                                    exactOk = verify_c_guards(dt, stgC.contents, sz->M, sz->N,
                                                              pitchC, viewOffset, tailGuard, cBytes);
                            }
                            if (sliced)
                                printf("sliced dtype=%s size=%s guard=%s\n", dt->name, sz->name,
                                       exactOk ? "PASS" : "FAIL");

                            // Random-data tolerance run once per floating-point dtype.
                            if (exactOk && runRandom && !dt->isInt && !randomChecked[di]) {
                                memset(stgC.contents, sliced ? 0xCD : 0, cBytes);
                                fill_random_inputs(dt, aView, bView, sz->M, sz->N, sz->K, pitchA, pitchB);
                                [cmd beginCommandBufferWithAllocator:allocator];
                                id<MTL4ComputeCommandEncoder> rStage = [cmd computeCommandEncoder];
                                [rStage copyFromBuffer:stgA sourceOffset:0 toBuffer:devA destinationOffset:0 size:aBytes];
                                [rStage copyFromBuffer:stgB sourceOffset:0 toBuffer:devB destinationOffset:0 size:bBytes];
                                [rStage copyFromBuffer:stgC sourceOffset:0 toBuffer:devC destinationOffset:0 size:cBytes];
                                [rStage endEncoding];
                                [cmd endCommandBuffer];
                                submit_and_wait(queue, cmd, event, &eventVal, NULL);
                                [allocator reset];

                                [cmd beginCommandBufferWithAllocator:allocator];
                                id<MTL4ComputeCommandEncoder> rEnc = [cmd computeCommandEncoder];
                                [rEnc setComputePipelineState:pipeline];
                                [rEnc setArgumentTable:table];
                                [rEnc dispatchThreadgroups:grid threadsPerThreadgroup:local];
                                [rEnc barrierAfterEncoderStages:MTLStageDispatch
                                            beforeEncoderStages:MTLStageBlit
                                              visibilityOptions:MTL4VisibilityOptionDevice];
                                [rEnc copyFromBuffer:devC sourceOffset:0 toBuffer:stgC destinationOffset:0 size:cBytes];
                                [rEnc endEncoding];
                                [cmd endCommandBuffer];
                                submit_and_wait(queue, cmd, event, &eventVal, NULL);
                                [allocator reset];

                                exactOk = verify_random_output(dt, aView, bView, cView,
                                                               sz->M, sz->N, sz->K,
                                                               pitchA, pitchB, pitchC);
                                if (exactOk && sliced)
                                    exactOk = verify_c_guards(dt, stgC.contents, sz->M, sz->N,
                                                              pitchC, viewOffset, tailGuard, cBytes);
                                randomChecked[di] = true;
                            }

                            // 5 warmups + 20 timed iterations, timed via MTL4CounterHeap with feedback-window fallback.
                            enum { kWarmups = 5, kIters = 20 };
                            double samplesMs[kIters] = { 0.0 };
                            const char *qLabel = "gfx";
                            for (int it = -kWarmups; it < kIters; ++it) {
                                if (counters) [counters invalidateCounterRange:NSMakeRange(0, 2)];
                                [cmd beginCommandBufferWithAllocator:allocator];
                                id<MTL4ComputeCommandEncoder> tEnc = [cmd computeCommandEncoder];
                                [tEnc setComputePipelineState:pipeline];
                                [tEnc setArgumentTable:table];
                                if (counters)
                                    [tEnc writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                                               intoHeap:counters atIndex:0];
                                for (uint32_t b = 0; b < sz->batchDispatches; ++b)
                                    [tEnc dispatchThreadgroups:grid threadsPerThreadgroup:local];
                                if (counters)
                                    [tEnc writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
                                                               intoHeap:counters atIndex:1];
                                [tEnc endEncoding];
                                [cmd endCommandBuffer];

                                double fbSec = 0.0;
                                const double t0 = now_sec();
                                submit_and_wait(queue, cmd, event, &eventVal, &fbSec);
                                const double hostSec = now_sec() - t0;
                                qLabel = command_queue_label(cmd, queue);

                                if (it >= 0) {
                                    double gpuSec = 0.0;
                                    if (counters && tsFreq > 0u) {
                                        NSData *raw = [counters resolveCounterRange:NSMakeRange(0, 2)];
                                        if (raw && raw.length == 2u * sizeof(MTL4TimestampHeapEntry)) {
                                            const MTL4TimestampHeapEntry *ts = raw.bytes;
                                            if (ts[1].timestamp > ts[0].timestamp)
                                                gpuSec = (double)(ts[1].timestamp - ts[0].timestamp) / (double)tsFreq;
                                        }
                                    }
                                    if (!(gpuSec > 0.0)) gpuSec = fbSec > 0.0 ? fbSec : hostSec;
                                    samplesMs[it] = gpuSec * 1e3;
                                }
                                [allocator reset];
                            }

                            qsort(samplesMs, kIters, sizeof(double), cmp_double);
                            const double medianMs = 0.5 * (samplesMs[kIters / 2 - 1] + samplesMs[kIters / 2]);
                            const double totalFlops = 2.0 * (double)sz->M * (double)sz->N * (double)sz->K * (double)sz->batchDispatches;
                            const double tflops = medianMs > 0.0 ? (totalFlops / (medianMs * 1e-3)) / 1e12 : 0.0;

                            printf("%s %u %u %u %s %.3f %.3f exact=%s path=%s queue=%s\n",
                                   v->name, sz->M, sz->N, sz->K, dt->name,
                                   tflops, medianMs,
                                   exactOk ? "PASS" : "FAIL",
                                   pathLabel, qLabel);
                            if (!exactOk) anyFail = true;
                        }
                    }
                }
            }
            require_ok(ranGemm, "no matching GEMM pipeline ran");
            return anyFail ? 1 : 0;
        }
    }
    return 77;
}
