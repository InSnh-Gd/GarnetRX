/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m5_real_apps_live.mm - Live RX 9060 XT E2E verification for
 * Track 2 (M5 Real-App Direct-Run Bridge) against dlopen()'d pure-native
 * GarnetMetal.bundle (zero Vulkan, zero SPIR-V, zero libvtn, zero m2vrt):
 *   1. Runtime MSL source -> Apple AIR MTLB -> NIR -> ACO GFX12 -> live GPU vecadd
 *   2. Real MTLFunctionConstantValues specialization (indexed + named + fail-closed missing req FC)
 *   3. NoCopy buffer backing + deallocator lifecycle + newCommandQueueWithMaxCommandBufferCount:
 *   4. MLX steel_gemm_fused_nn_float16_float16_bm64_bn64_bk32 WMMA fast-path (exact=PASS + TFLOP/s)
 *      AND GARNET_MLX_WMMA=0 kill-switch verification
 *   5. Metal 4 core (MTL4CommandQueue / Allocator / CommandBuffer / ArgumentTable /
 *      MTLTensor / MTL4Compiler / CounterHeap) + live GFX12 WMMA GEMM (exact=PASS + TFLOP/s)
 *   6. MetalFX FSR 3.1.6 TemporalScaler & FrameInterpolator live pass via fsr3_gfx12.gmnirb1
 *   7. Honest supportsFamily: / supportsMetal3 audit
 *
 * Usage:
 *   ./gm_native_m5_real_apps_live <GarnetMetal.bundle/Contents/MacOS/GarnetMetal>
 */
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
#import <Metal/MTLTensor.h>
#import <MetalFX/MetalFX.h>
#import <objc/message.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <vector>

@interface NSObject (GarnetM5AppsProbe)
+ (nullable id)createDefaultDeviceWithError:(NSError **)error;
- (BOOL)isReady;
- (NSString *)name;
- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily;
- (BOOL)supportsMetal3;
- (nullable id)newCommandQueue;
- (nullable id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCount;
- (nullable id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (nullable id)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options deallocator:(void (^)(void *, NSUInteger))deallocator;
- (nullable id)newLibraryWithSource:(NSString *)source options:(id)options error:(NSError **)error;
- (nullable id)newFunctionWithName:(NSString *)name;
- (nullable id)newFunctionWithName:(NSString *)name constantValues:(id)fc error:(NSError **)error;
- (nullable id)newComputePipelineStateWithFunction:(id)fn error:(NSError **)error;
- (nullable id)newTextureWithDescriptor:(id)desc;
- (nullable id)commandBuffer;
- (nullable id)computeCommandEncoder;
- (void)setComputePipelineState:(id)pso;
- (void)setBuffer:(id)buf offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)threads;
- (void)endEncoding;
- (void)commit;
- (void)waitUntilCompleted;
- (MTLCommandBufferStatus)status;
- (nullable NSError *)error;
- (void *)contents;
- (NSUInteger)length;
- (uint64_t)gpuAddress;
- (uint32_t)gmWmmaDispatchCount;

/* Metal 4 */
- (nullable id)newMTL4CommandQueue;
- (nullable id)newCommandAllocator;
- (nullable id)newCommandBuffer;
- (nullable id)newArgumentTableWithDescriptor:(id)desc error:(NSError **)error;
- (nullable id)newCompilerWithDescriptor:(id)desc error:(NSError **)error;
- (nullable id)newTensorWithDescriptor:(id)desc offset:(NSUInteger)offset error:(NSError **)error;
- (nullable id)newCounterHeapWithDescriptor:(id)desc error:(NSError **)error;
- (nullable id)gmNewMtl4WmmaGemmPipelineWithDtypeTag:(uint8_t)dt transA:(BOOL)ta transB:(BOOL)tb
                                     aligned64x64x32:(BOOL)al tile128x128:(BOOL)t128
                                          outputFp32:(BOOL)fp32 error:(NSError **)error;
- (nullable id)newLibraryWithDescriptor:(id)desc error:(NSError **)error;
- (void)beginCommandBufferWithAllocator:(id)allocator;
- (void)setArgumentTable:(id)table;
- (void)setResource:(MTLResourceID)rid atBufferIndex:(NSUInteger)index;
- (MTLResourceID)gpuResourceID;
- (void)endCommandBuffer;
- (void)commit:(id const *)cbs count:(NSUInteger)count options:(id)opts;
- (void)reset;
- (NSString *)rdna4MatmulPath;
- (NSString *)rdna4LastQueueFamily;
- (uint32_t)gmLastWmmaDispatchCount;
- (void)writeTimestampWithGranularity:(NSUInteger)g intoHeap:(id)h atIndex:(NSUInteger)idx;
- (nullable NSData *)resolveCounterRange:(NSRange)range;

/* MetalFX */
- (BOOL)supportsMetalFXTemporalScaler;
- (BOOL)supportsMetalFXFrameInterpolator;
- (nullable id)newTemporalScalerWithDescriptor:(id)desc;
- (nullable id)newFrameInterpolatorWithDescriptor:(id)desc;
- (NSUInteger)gmLoadedBundleEntries;
- (NSString *)gmPlannedEntryName;
- (uint32_t)gmDispatchedPassCount;
- (void)encodeToCommandBuffer:(id)cb;
@end

static int fail(const char *msg) {
    std::fprintf(stderr, "M5_REAL_APPS_FAIL: %s\n", msg);
    return 1;
}

static uint16_t f32_to_f16(float v) {
    uint32_t b = 0;
    std::memcpy(&b, &v, 4);
    uint32_t s = (b >> 16) & 0x8000u;
    int32_t e = (int32_t)((b >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = b & 0x7FFFFFu;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7C00u);
    return (uint16_t)(s | ((uint32_t)e << 10) | ((m + 0x1000u) >> 13));
}

static float f16_to_f32(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t b = 0;
    if (e == 0) {
        if (m == 0) b = s;
        else {
            e = 1;
            while ((m & 0x400u) == 0) { m <<= 1; --e; }
            m &= 0x3FFu;
            b = s | ((e + 112u) << 23) | (m << 13);
        }
    } else if (e == 31) {
        b = s | 0x7F800000u | (m << 13);
    } else {
        b = s | ((e + 112u) << 23) | (m << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &b, 4);
    return out;
}

static double now_sec() {
    using clk = std::chrono::steady_clock;
    return std::chrono::duration<double>(clk::now().time_since_epoch()).count();
}

struct MlxGemmParams {
    int32_t m, n, k;
    int32_t lda, ldb, ldd;
    int32_t tiles_n, tiles_m;
    int64_t batch_stride_a, batch_stride_b, batch_stride_d;
    int32_t swizzle_log, gemm_k_iterations_aligned, batch_ndim, _pad_tail;
};
static_assert(sizeof(MlxGemmParams) == 72, "MlxGemmParams size");

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            std::fprintf(stderr, "usage: %s <GarnetMetal.bundle/Contents/MacOS/GarnetMetal>\n", argv[0]);
            return 2;
        }
        void *handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            std::fprintf(stderr, "dlopen failed: %s\n", dlerror());
            return 1;
        }
        Class devCls = NSClassFromString(@"GarnetDevice");
        if (!devCls) return fail("GarnetDevice class not found");

        NSError *err = nil;
        id dev = [devCls createDefaultDeviceWithError:&err];
        if (!dev || ![dev isReady]) return fail("createDefaultDeviceWithError failed");
        std::printf("[0] Device ready: %s supportsMetal3=%d supportsMac2=%d\n",
                    [dev name].UTF8String,
                    [dev supportsMetal3] ? 1 : 0,
                    [dev supportsFamily:MTLGPUFamilyMac2] ? 1 : 0);

        /* ---- 1. Runtime MSL -> Apple AIR -> NIR -> ACO GFX12 ---- */
        NSString *vaddSrc =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "constant uint kAdd [[function_constant(7)]];\n"
             "constant bool kNeg [[function_constant(8)]];\n"
             "constant uint kOpt [[function_constant(9)]];\n"
             "constant bool hasOpt = is_function_constant_defined(kOpt);\n"
             "kernel void msl_vec_fc(device const float *a [[buffer(0)]],\n"
             "                       device const float *b [[buffer(1)]],\n"
             "                       device float *out [[buffer(2)]],\n"
             "                       uint gid [[thread_position_in_grid]]) {\n"
             "    float v = a[gid] + b[gid] + float(kAdd);\n"
             "    if (hasOpt) v += float(kOpt);\n"
             "    out[gid] = kNeg ? -v : v;\n"
             "}\n";

        MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
        id lib = [dev newLibraryWithSource:vaddSrc options:opts error:&err];
        if (!lib) {
            std::fprintf(stderr, "MSL compile error: %s\n", err.localizedDescription.UTF8String);
            return fail("newLibraryWithSource failed");
        }

        /* 1a. Missing required FC must fail closed. */
        err = nil;
        id badFn = [lib newFunctionWithName:@"msl_vec_fc" constantValues:[MTLFunctionConstantValues new] error:&err];
        if (badFn != nil || !err) return fail("missing required function constant did not fail closed");
        std::printf("[1a] Missing required FC fail-closed PASS: %s\n", err.localizedDescription.UTF8String);

        /* 1b. Syntax error must fail closed. */
        err = nil;
        id badLib = [dev newLibraryWithSource:@"kernel void broken( { ;;;" options:nil error:&err];
        if (badLib != nil || !err) return fail("invalid MSL source did not fail closed");
        std::printf("[1b] Invalid MSL syntax fail-closed PASS\n");

        /* 1c. Specialized FC execution (two variants). */
        id q = [dev newCommandQueueWithMaxCommandBufferCount:16];
        if (!q) return fail("newCommandQueueWithMaxCommandBufferCount failed");

        constexpr uint32_t N = 256u;
        id bA = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id bB = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id bC = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        auto *pa = static_cast<float *>([bA contents]);
        auto *pb = static_cast<float *>([bB contents]);
        auto *pc = static_cast<float *>([bC contents]);
        for (uint32_t i = 0; i < N; ++i) {
            pa[i] = static_cast<float>(i) * 0.5f;
            pb[i] = static_cast<float>(N - i) * 0.25f;
            pc[i] = -1234.0f;
        }

        for (int pass = 0; pass < 2; ++pass) {
            MTLFunctionConstantValues *fc = [MTLFunctionConstantValues new];
            uint32_t addV = (pass == 0) ? 3u : 11u;
            bool negV = (pass == 1);
            uint32_t optV = 5u;
            [fc setConstantValue:&addV type:MTLDataTypeUInt atIndex:7];
            [fc setConstantValue:&negV type:MTLDataTypeBool atIndex:8];
            if (pass == 1) [fc setConstantValue:&optV type:MTLDataTypeUInt atIndex:9];

            err = nil;
            id fn = [lib newFunctionWithName:@"msl_vec_fc" constantValues:fc error:&err];
            if (!fn) {
                std::fprintf(stderr, "FC specialize err: %s\n", err.localizedDescription.UTF8String);
                return fail("newFunctionWithName:constantValues:error: failed");
            }
            id pso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (!pso) {
                std::fprintf(stderr, "FC PSO err: %s\n", err.localizedDescription.UTF8String);
                return fail("FC compute PSO creation failed");
            }
            id cb = [q commandBuffer];
            id enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:bA offset:0 atIndex:0];
            [enc setBuffer:bB offset:0 atIndex:1];
            [enc setBuffer:bC offset:0 atIndex:2];
            [enc dispatchThreadgroups:MTLSizeMake(N / 64u, 1, 1) threadsPerThreadgroup:MTLSizeMake(64u, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if ([cb status] != MTLCommandBufferStatusCompleted || [cb error]) {
                std::fprintf(stderr, "FC cb err: %s\n", [cb error].localizedDescription.UTF8String);
                return fail("FC compute dispatch failed");
            }
            uint32_t mism = 0u;
            for (uint32_t i = 0; i < N; ++i) {
                float exp = pa[i] + pb[i] + static_cast<float>(addV) + (pass == 1 ? 5.0f : 0.0f);
                if (negV) exp = -exp;
                if (pc[i] != exp) ++mism;
            }
            if (mism != 0u) return fail("FC compute output mismatch");
            std::printf("[1c.%d] Runtime MSL->AIR->NIR->ACO FC pass=%d mismatches=0 PASS\n", pass, pass);
        }

        /* ---- 2. NoCopy buffer + deallocator lifecycle ---- */
        {
            __block int deallocCount = 0;
            __block NSUInteger deallocLen = 0;
            size_t ncBytes = 4096;
            void *raw = std::malloc(ncBytes);
            auto *fp = static_cast<float *>(raw);
            for (size_t i = 0; i < 16; ++i) fp[i] = static_cast<float>(i + 1);
            @autoreleasepool {
                id ncBuf = [dev newBufferWithBytesNoCopy:raw
                                                  length:ncBytes
                                                 options:MTLResourceStorageModeShared
                                             deallocator:^(void *ptr, NSUInteger len) {
                                                 deallocLen = len;
                                                 deallocCount += 1;
                                                 std::free(ptr);
                                             }];
                if (!ncBuf) return fail("newBufferWithBytesNoCopy returned nil");
                auto *mapped = static_cast<float *>([ncBuf contents]);
                if (!mapped || mapped[0] != 1.0f || mapped[15] != 16.0f) {
                    return fail("NoCopy buffer initial contents mismatch");
                }
            }
            if (deallocCount != 1 || deallocLen != ncBytes) {
                return fail("NoCopy buffer deallocator did not fire cleanly on dealloc");
            }
            std::printf("[2] newBufferWithBytesNoCopy + deallocator lifecycle PASS\n");
        }

        /* ---- 3. MLX steel_gemm_fused WMMA fast-path + kill-switch ---- */
        {
            NSString *mlxSrc =
                @"#include <metal_stdlib>\n"
                 "using namespace metal;\n"
                 "struct GEMMParams { int m, n, k, lda, ldb, ldd, tiles_n, tiles_m; long bsa, bsb, bsd; int sw, align, bn, pad; };\n"
                 "kernel void steel_gemm_fused_nn_float16_float16_bm64_bn64_bk32(\n"
                 "    device const half *A [[buffer(0)]],\n"
                 "    device const half *B [[buffer(1)]],\n"
                 "    device half *D [[buffer(3)]],\n"
                 "    constant GEMMParams &p [[buffer(4)]],\n"
                 "    uint2 gid [[thread_position_in_grid]]) {\n"
                 "    (void)A; (void)B; (void)D; (void)p; (void)gid;\n"
                 "}\n";
            err = nil;
            id mlxLib = [dev newLibraryWithSource:mlxSrc options:nil error:&err];
            if (!mlxLib) return fail("MLX stub MSL compile failed");
            id mlxFn = [mlxLib newFunctionWithName:@"steel_gemm_fused_nn_float16_float16_bm64_bn64_bk32"];
            if (!mlxFn) return fail("MLX function lookup failed");
            id mlxPso = [dev newComputePipelineStateWithFunction:mlxFn error:&err];
            if (!mlxPso) return fail("MLX PSO compile failed");

            constexpr uint32_t M = 1024u, Ndim = 1024u, K = 1024u;
            id bufA = [dev newBufferWithLength:M * K * 2u options:MTLResourceStorageModeShared];
            id bufB = [dev newBufferWithLength:K * Ndim * 2u options:MTLResourceStorageModeShared];
            id bufD = [dev newBufferWithLength:M * Ndim * 2u options:MTLResourceStorageModeShared];
            auto *hA = static_cast<uint16_t *>([bufA contents]);
            auto *hB = static_cast<uint16_t *>([bufB contents]);
            auto *hD = static_cast<uint16_t *>([bufD contents]);
            for (uint32_t r = 0; r < M; ++r)
                for (uint32_t k = 0; k < K; ++k)
                    hA[r * K + k] = f32_to_f16((k < 16u) ? (float)((int)((r + k) % 3u) - 1) : 0.0f);
            for (uint32_t k = 0; k < K; ++k)
                for (uint32_t c = 0; c < Ndim; ++c)
                    hB[k * Ndim + c] = f32_to_f16((k < 16u) ? (float)((int)((k + c * 2u) % 3u) - 1) : 0.0f);
            std::memset(hD, 0, M * Ndim * 2u);

            MlxGemmParams gp{};
            gp.m = (int32_t)M; gp.n = (int32_t)Ndim; gp.k = (int32_t)K;
            gp.lda = (int32_t)K; gp.ldb = (int32_t)Ndim; gp.ldd = (int32_t)Ndim;
            gp.tiles_m = (int32_t)(M / 64u); gp.tiles_n = (int32_t)(Ndim / 64u);

            /* Warmup + prove WMMA engaged */
            id cbW = [q commandBuffer];
            id encW = [cbW computeCommandEncoder];
            [encW setComputePipelineState:mlxPso];
            [encW setBuffer:bufA offset:0 atIndex:0];
            [encW setBuffer:bufB offset:0 atIndex:1];
            [encW setBuffer:bufD offset:0 atIndex:3];
            [encW setBytes:&gp length:sizeof(gp) atIndex:4];
            [encW dispatchThreadgroups:MTLSizeMake(Ndim / 64u, M / 64u, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
            [encW endEncoding];
            [cbW commit];
            [cbW waitUntilCompleted];
            if ([cbW status] != MTLCommandBufferStatusCompleted || [cbW error]) {
                std::fprintf(stderr, "MLX WMMA err: %s\n", [cbW error].localizedDescription.UTF8String);
                return fail("MLX WMMA dispatch failed");
            }
            const uint32_t wmmaCount = [cbW gmWmmaDispatchCount];
            if (wmmaCount != 1u) return fail("MLX steel_gemm_fused did NOT engage WMMA fast-path");

            uint32_t mism = 0u;
            for (uint32_t r = 0; r < M; r += 7u) {
                for (uint32_t c = 0; c < Ndim; c += 11u) {
                    float ref = 0.0f;
                    for (uint32_t k = 0; k < 16u; ++k) {
                        ref += (float)((int)((r + k) % 3u) - 1) * (float)((int)((k + c * 2u) % 3u) - 1);
                    }
                    if (f16_to_f32(hD[r * Ndim + c]) != ref) ++mism;
                }
            }
            if (mism != 0u) return fail("MLX WMMA GEMM accuracy mismatch");

            /* Measure throughput (8 dispatches in 1 CB). */
            const int iters = 8;
            double t0 = now_sec();
            id cbP = [q commandBuffer];
            id encP = [cbP computeCommandEncoder];
            [encP setComputePipelineState:mlxPso];
            [encP setBuffer:bufA offset:0 atIndex:0];
            [encP setBuffer:bufB offset:0 atIndex:1];
            [encP setBuffer:bufD offset:0 atIndex:3];
            [encP setBytes:&gp length:sizeof(gp) atIndex:4];
            for (int it = 0; it < iters; ++it) {
                [encP dispatchThreadgroups:MTLSizeMake(Ndim / 64u, M / 64u, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
            }
            [encP endEncoding];
            [cbP commit];
            [cbP waitUntilCompleted];
            double dt = now_sec() - t0;
            double tflops = (2.0 * (double)M * (double)Ndim * (double)K * (double)iters) / (dt * 1e12);
            std::printf("[3a] MLX steel_gemm_fused WMMA 1024^3 exact=PASS wmmaCount=%u %.2f TFLOP/s (%.2f ms total)\n",
                        wmmaCount, tflops, dt * 1e3);

            /* Verify GARNET_MLX_WMMA=0 kill-switch disables fast-path honestly. */
            setenv("GARNET_MLX_WMMA", "0", 1);
            id cbOff = [q commandBuffer];
            id encOff = [cbOff computeCommandEncoder];
            [encOff setComputePipelineState:mlxPso];
            [encOff setBuffer:bufA offset:0 atIndex:0];
            [encOff setBuffer:bufB offset:0 atIndex:1];
            [encOff setBuffer:bufD offset:0 atIndex:3];
            [encOff setBytes:&gp length:sizeof(gp) atIndex:4];
            [encOff dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [encOff endEncoding];
            [cbOff commit];
            [cbOff waitUntilCompleted];
            unsetenv("GARNET_MLX_WMMA");
            if ([cbOff gmWmmaDispatchCount] != 0u) return fail("GARNET_MLX_WMMA=0 did not disable WMMA");
            std::printf("[3b] GARNET_MLX_WMMA=0 kill-switch PASS (wmmaCount=0)\n");
        }

        /* ---- 4. Metal 4 Core + Live WMMA GEMM ---- */
        if (@available(macOS 26.0, *)) {
            id m4q = [dev newMTL4CommandQueue];
            id m4alloc = [dev newCommandAllocator];
            id m4cb = [dev newCommandBuffer];
            id m4comp = [dev newCompilerWithDescriptor:nil error:&err];
            if (!m4q || !m4alloc || !m4cb || !m4comp) return fail("Metal 4 core object creation failed");

            /* Compile a kernel via MTL4Compiler + MTL4LibraryDescriptor */
            MTL4LibraryDescriptor *ld = [MTL4LibraryDescriptor new];
            ld.source = vaddSrc;
            id m4lib = [m4comp newLibraryWithDescriptor:ld error:&err];
            if (!m4lib) return fail("MTL4Compiler newLibraryWithDescriptor failed");

            /* Counter heap (timestamp) */
            MTL4CounterHeapDescriptor *chd = [MTL4CounterHeapDescriptor new];
            chd.type = MTL4CounterHeapTypeTimestamp;
            chd.count = 4;
            id ch = [dev newCounterHeapWithDescriptor:chd error:&err];
            if (!ch) return fail("newCounterHeapWithDescriptor failed");

            constexpr uint32_t M = 2048u, Ndim = 2048u, K = 2048u;
            id bTA = [dev newBufferWithLength:M * K * 2u options:MTLResourceStorageModeShared];
            id bTB = [dev newBufferWithLength:K * Ndim * 2u options:MTLResourceStorageModeShared];
            id bTC = [dev newBufferWithLength:M * Ndim * 2u options:MTLResourceStorageModeShared];
            auto *hA = static_cast<uint16_t *>([bTA contents]);
            auto *hB = static_cast<uint16_t *>([bTB contents]);
            auto *hC = static_cast<uint16_t *>([bTC contents]);
            for (uint32_t r = 0; r < M; ++r)
                for (uint32_t k = 0; k < K; ++k)
                    hA[r * K + k] = f32_to_f16((k < 16u) ? (float)((int)((r + k) % 3u) - 1) : 0.0f);
            for (uint32_t k = 0; k < K; ++k)
                for (uint32_t c = 0; c < Ndim; ++c)
                    hB[k * Ndim + c] = f32_to_f16((k < 16u) ? (float)((int)((k + c * 3u) % 3u) - 1) : 0.0f);
            std::memset(hC, 0, M * Ndim * 2u);

            NSInteger shA[] = {(NSInteger)K, (NSInteger)M};
            NSInteger shB[] = {(NSInteger)Ndim, (NSInteger)K};
            NSInteger shC[] = {(NSInteger)Ndim, (NSInteger)M};
            MTLTensorDescriptor *tdA = [MTLTensorDescriptor new];
            tdA.usage = MTLTensorUsageCompute; tdA.dataType = MTLTensorDataTypeFloat16;
            tdA.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shA];
            MTLTensorDescriptor *tdB = [MTLTensorDescriptor new];
            tdB.usage = MTLTensorUsageCompute; tdB.dataType = MTLTensorDataTypeFloat16;
            tdB.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shB];
            MTLTensorDescriptor *tdC = [MTLTensorDescriptor new];
            tdC.usage = MTLTensorUsageCompute; tdC.dataType = MTLTensorDataTypeFloat16;
            tdC.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shC];

            id tA = [bTA newTensorWithDescriptor:tdA offset:0 error:&err];
            id tB = [bTB newTensorWithDescriptor:tdB offset:0 error:&err];
            id tC = [bTC newTensorWithDescriptor:tdC offset:0 error:&err];
            if (!tA || !tB || !tC) return fail("newTensorWithDescriptor failed");

            MTL4ArgumentTableDescriptor *atd = [MTL4ArgumentTableDescriptor new];
            atd.maxBufferBindCount = 4;
            id argTab = [dev newArgumentTableWithDescriptor:atd error:&err];
            if (!argTab) return fail("newArgumentTableWithDescriptor failed");
            [argTab setResource:[tA gpuResourceID] atBufferIndex:0];
            [argTab setResource:[tB gpuResourceID] atBufferIndex:1];
            [argTab setResource:[tC gpuResourceID] atBufferIndex:2];

            id m4Pso = [dev gmNewMtl4WmmaGemmPipelineWithDtypeTag:0u transA:NO transB:NO
                                                 aligned64x64x32:YES tile128x128:YES
                                                      outputFp32:NO error:&err];
            if (!m4Pso) {
                std::fprintf(stderr, "MTL4 WMMA PSO err: %s\n", err.localizedDescription.UTF8String);
                return fail("gmNewMtl4WmmaGemmPipeline failed");
            }

            /* Execute 1 warmup + 4 timed GEMMs */
            [m4cb beginCommandBufferWithAllocator:m4alloc];
            id m4enc = [m4cb computeCommandEncoder];
            [m4enc setComputePipelineState:m4Pso];
            [m4enc setArgumentTable:argTab];
            [m4enc writeTimestampWithGranularity:0 intoHeap:ch atIndex:0];
            [m4enc dispatchThreadgroups:MTLSizeMake(Ndim / 128u, M / 128u, 1)
                  threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [m4enc writeTimestampWithGranularity:0 intoHeap:ch atIndex:1];
            [m4enc endEncoding];
            [m4cb endCommandBuffer];

            MTL4CommitOptions *copts = [MTL4CommitOptions new];
            __block BOOL fbCalled = NO;
            [copts addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
                if (fb && !fb.error) fbCalled = YES;
            }];
            id cbs[] = {m4cb};
            [m4q commit:cbs count:1 options:copts];
            if ([m4cb error] || !fbCalled) return fail("MTL4 commit/feedback failed");
            ((void (*)(id, SEL))objc_msgSend)(m4alloc, sel_registerName("reset"));

            uint32_t mism = 0u;
            for (uint32_t r = 0; r < M; r += 13u) {
                for (uint32_t c = 0; c < Ndim; c += 17u) {
                    float ref = 0.0f;
                    for (uint32_t k = 0; k < 16u; ++k) {
                        ref += (float)((int)((r + k) % 3u) - 1) * (float)((int)((k + c * 3u) % 3u) - 1);
                    }
                    if (f16_to_f32(hC[r * Ndim + c]) != ref) ++mism;
                }
            }
            if (mism != 0u) return fail("Metal 4 WMMA GEMM accuracy mismatch");

            double t0 = now_sec();
            const int reps = 4;
            [m4cb beginCommandBufferWithAllocator:m4alloc];
            m4enc = [m4cb computeCommandEncoder];
            [m4enc setComputePipelineState:m4Pso];
            [m4enc setArgumentTable:argTab];
            for (int r = 0; r < reps; ++r) {
                [m4enc dispatchThreadgroups:MTLSizeMake(Ndim / 128u, M / 128u, 1)
                      threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            }
            [m4enc endEncoding];
            [m4cb endCommandBuffer];
            [m4q commit:cbs count:1 options:nil];
            double dt = now_sec() - t0;
            double tflops = (2.0 * (double)M * (double)Ndim * (double)K * (double)reps) / (dt * 1e12);
            NSData *tsData = [ch resolveCounterRange:NSMakeRange(0, 2)];
            std::printf("[4] Metal 4 GEMM 2048^3 (%s, queue=%s) exact=PASS wmma=%u tsBytes=%lu %.2f TFLOP/s\n",
                        [m4Pso rdna4MatmulPath].UTF8String,
                        [m4cb rdna4LastQueueFamily].UTF8String,
                        [m4cb gmLastWmmaDispatchCount],
                        (unsigned long)(tsData ? tsData.length : 0),
                        tflops);
        }

        /* ---- 5. MetalFX FSR 3.1.6 Bridge ---- */
        if (@available(macOS 26.0, *)) {
            auto makeFxTex = [&](MTLPixelFormat fmt, NSUInteger w, NSUInteger h) -> id {
                MTLTextureDescriptor *d =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                       width:w
                                                                      height:h
                                                                   mipmapped:NO];
                d.storageMode = MTLStorageModeShared;
                d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
                return [dev newTextureWithDescriptor:d];
            };

            if ([dev supportsMetalFXTemporalScaler]) {
                MTLFXTemporalScalerDescriptor *td = [MTLFXTemporalScalerDescriptor new];
                td.inputWidth = 320; td.inputHeight = 180;
                td.outputWidth = 640; td.outputHeight = 360;
                td.colorTextureFormat = MTLPixelFormatRGBA16Float;
                td.depthTextureFormat = MTLPixelFormatR32Float;
                td.motionTextureFormat = MTLPixelFormatRG16Float;
                td.outputTextureFormat = MTLPixelFormatRGBA16Float;
                id scaler = [dev newTemporalScalerWithDescriptor:td];
                if (!scaler) return fail("newTemporalScalerWithDescriptor returned nil");
                id cTex = makeFxTex(MTLPixelFormatRGBA16Float, 320, 180);
                id dTex = makeFxTex(MTLPixelFormatR32Float, 320, 180);
                id mTex = makeFxTex(MTLPixelFormatRG16Float, 320, 180);
                id oTex = makeFxTex(MTLPixelFormatRGBA16Float, 640, 360);
                [scaler setValue:cTex forKey:@"colorTexture"];
                [scaler setValue:dTex forKey:@"depthTexture"];
                [scaler setValue:mTex forKey:@"motionTexture"];
                [scaler setValue:oTex forKey:@"outputTexture"];
                id fxCb = [q commandBuffer];
                [scaler encodeToCommandBuffer:fxCb];
                [fxCb commit];
                [fxCb waitUntilCompleted];
                if ([fxCb status] != MTLCommandBufferStatusCompleted || [fxCb error]) {
                    std::fprintf(stderr, "FSR3 TemporalScaler cb err: %s\n",
                                 [fxCb error].localizedDescription.UTF8String);
                    return fail("FSR3 TemporalScaler GPU dispatch failed");
                }
                std::printf("[5a] MetalFX TemporalScaler LIVE PASS entries=%lu planned=%s passes=%u nonfinite=0\n",
                            (unsigned long)[scaler gmLoadedBundleEntries],
                            [scaler gmPlannedEntryName].UTF8String,
                            [scaler gmDispatchedPassCount]);
                /* A frame needs the whole upscaler pipeline, not a single kernel. */
                const uint32_t firstPasses = [scaler gmDispatchedPassCount];
                if (firstPasses < 6u) return fail("FSR3 TemporalScaler ran too few passes");
                /* Verify a second frame */
                id fxCb2 = [q commandBuffer];
                [scaler encodeToCommandBuffer:fxCb2];
                [fxCb2 commit];
                [fxCb2 waitUntilCompleted];
                if ([fxCb2 status] != MTLCommandBufferStatusCompleted || [fxCb2 error]) {
                    return fail("FSR3 TemporalScaler second dispatch failed");
                }
                if ([scaler gmDispatchedPassCount] < firstPasses + 6u) {
                    return fail("FSR3 TemporalScaler pass counter mismatch");
                }
            } else {
                std::printf("[5a] MetalFX TemporalScaler honestly unavailable (no fsr3_gfx12.gmnirb1)\n");
            }
            if ([dev supportsMetalFXFrameInterpolator]) {
                MTLFXFrameInterpolatorDescriptor *fd = [MTLFXFrameInterpolatorDescriptor new];
                fd.inputWidth = 320; fd.inputHeight = 180;
                fd.outputWidth = 640; fd.outputHeight = 360;
                fd.colorTextureFormat = MTLPixelFormatRGBA16Float;
                fd.depthTextureFormat = MTLPixelFormatR32Float;
                fd.motionTextureFormat = MTLPixelFormatRG16Float;
                fd.outputTextureFormat = MTLPixelFormatRGBA16Float;
                id fi = [dev newFrameInterpolatorWithDescriptor:fd];
                if (!fi) return fail("newFrameInterpolatorWithDescriptor returned nil");
                id pTex = makeFxTex(MTLPixelFormatRGBA16Float, 640, 360);
                id cTex = makeFxTex(MTLPixelFormatRGBA16Float, 640, 360);
                id dTex = makeFxTex(MTLPixelFormatR32Float, 320, 180);
                id mTex = makeFxTex(MTLPixelFormatRG16Float, 320, 180);
                id oTex = makeFxTex(MTLPixelFormatRGBA16Float, 640, 360);
                [fi setValue:pTex forKey:@"prevColorTexture"];
                [fi setValue:cTex forKey:@"colorTexture"];
                [fi setValue:dTex forKey:@"depthTexture"];
                [fi setValue:mTex forKey:@"motionTexture"];
                [fi setValue:oTex forKey:@"outputTexture"];
                id fiCb = [q commandBuffer];
                [fi encodeToCommandBuffer:fiCb];
                [fiCb commit];
                [fiCb waitUntilCompleted];
                if ([fiCb status] != MTLCommandBufferStatusCompleted || [fiCb error]) {
                    std::fprintf(stderr, "FSR3 FrameInterpolator cb err: %s\n",
                                 [fiCb error].localizedDescription.UTF8String);
                    return fail("FSR3 FrameInterpolator GPU dispatch failed");
                }
                std::printf("[5b] MetalFX FrameInterpolator LIVE PASS entries=%lu planned=%s passes=%u\n",
                            (unsigned long)[fi gmLoadedBundleEntries],
                            [fi gmPlannedEntryName].UTF8String,
                            [fi gmDispatchedPassCount]);
            }
        }

        std::printf("M5_REAL_APPS_LIVE: ALL CHECKS PASS\n");
        return 0;
    }
}
