// Metal 4 matmul2d 5x64 fused MLP (forward + backward, bias + ReLU) fixture (macOS 26+).
// Build via: bash src/garnet-metal/tests/run-metal-test.sh --build-only metal4-fused-mlp <out>
// Run:       GARNET_METAL4=1 <out>/test-metal4-fused-mlp [--system|--reference|--bundle PATH]
//                                                        [--dtype bf16|fp16] [--batch N] [--iters N]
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
#import <Metal/MTL4LibraryDescriptor.h>
#import <Metal/MTL4LibraryFunctionDescriptor.h>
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

enum {
    MLP_LAYERS = 5u,
    MLP_WIDTH  = 64u,
    MLP_TILE_M = 32u,
    MLP_SG     = 4u,
};

@interface NSObject (GarnetMetal4FusedMLPDebug)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
- (NSString *)rdna4MatmulPath;
@end

static void mlp_fail(const char *msg) __attribute__((noreturn));
static void mlp_fail(const char *msg) {
    fprintf(stderr, "METAL4_FUSED_MLP_FAIL %s\n", msg);
    _exit(1);
}

static void mlp_require(BOOL cond, const char *msg) {
    if (!cond) mlp_fail(msg);
}

static double mlp_now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint16_t mlp_f32_to_f16(float value) {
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

static float mlp_f16_to_f32(uint16_t h) {
    const uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t exp = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 1;
            while ((mant & 0x400u) == 0) { mant <<= 1; exp--; }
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

static uint16_t mlp_f32_to_bf16(float value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    const uint32_t lsb = (bits >> 16) & 1u;
    bits += 0x7fffu + lsb;
    return (uint16_t)(bits >> 16);
}

static float mlp_bf16_to_f32(uint16_t b) {
    const uint32_t bits = ((uint32_t)b) << 16;
    float out = 0.0f;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

typedef struct {
    const char *name;
    const char *mslType;
    NSInteger tensorType;
    bool isBF16;
} MlpDtype;

static const MlpDtype kMlpDtypes[] = {
    { "bf16", "bfloat", 121 /* MTLTensorDataTypeBFloat */, true  },
    { "fp16", "half",    16 /* MTLTensorDataTypeFloat16 */, false },
};

static uint16_t mlp_pack(const MlpDtype *dt, float v) {
    return dt->isBF16 ? mlp_f32_to_bf16(v) : mlp_f32_to_f16(v);
}

static float mlp_unpack(const MlpDtype *dt, uint16_t raw) {
    return dt->isBF16 ? mlp_bf16_to_f32(raw) : mlp_f16_to_f32(raw);
}

static id<MTLDevice> mlp_create_garnet_device(Class cls) {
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

// Sparse block-diagonal-like bounded weights so 5 chained 64-wide matmuls + bias + ReLU
// remain exact (zero rounding loss) in both BF16 and FP16 arithmetic.
static void mlp_fill_weights_and_bias(const MlpDtype *dt, uint16_t *weights, float *biases) {
    memset(weights, 0, (size_t)MLP_LAYERS * MLP_WIDTH * MLP_WIDTH * sizeof(uint16_t));
    for (uint32_t l = 0; l < MLP_LAYERS; ++l) {
        for (uint32_t c = 0; c < MLP_WIDTH; ++c) {
            // Pairwise sparse coupling: each output neuron sums 2 input channels with +/-0.5 or 1.0
            const uint32_t k0 = (c + l * 7u) % MLP_WIDTH;
            const uint32_t k1 = (c + l * 13u + 1u) % MLP_WIDTH;
            const float w0 = ((c + l) & 1u) ? 0.5f : 1.0f;
            const float w1 = ((c + l) & 2u) ? -0.5f : 0.5f;
            weights[(size_t)l * MLP_WIDTH * MLP_WIDTH + (size_t)k0 * MLP_WIDTH + c] = mlp_pack(dt, w0);
            if (k1 != k0) {
                weights[(size_t)l * MLP_WIDTH * MLP_WIDTH + (size_t)k1 * MLP_WIDTH + c] = mlp_pack(dt, w1);
            }
            biases[(size_t)l * MLP_WIDTH + c] = ((c % 4u) == 0u) ? 0.25f : -0.25f;
        }
    }
}

static void mlp_fill_inputs(const MlpDtype *dt, uint16_t *xIn, uint16_t *dYIn, uint32_t batch) {
    for (uint32_t r = 0; r < batch; ++r) {
        for (uint32_t c = 0; c < MLP_WIDTH; ++c) {
            const float xv = (float)((int)((r * 3u + c * 5u) % 5u) - 1) * 0.5f;
            const float gv = (float)((int)((r * 7u + c * 3u) % 3u) - 1) * 0.5f;
            xIn[(size_t)r * MLP_WIDTH + c] = mlp_pack(dt, xv);
            dYIn[(size_t)r * MLP_WIDTH + c] = mlp_pack(dt, gv);
        }
    }
}

static void mlp_cpu_forward_backward(const MlpDtype *dt,
                                     const uint16_t *xIn,
                                     const uint16_t *weights,
                                     const float *biases,
                                     const uint16_t *dYIn,
                                     uint32_t batch,
                                     float *refOut,
                                     float *refGradX) {
    const size_t nActs = (size_t)(MLP_LAYERS + 1u) * batch * MLP_WIDTH;
    float *acts = (float *)calloc(nActs, sizeof(float));
    uint8_t *reluMask = (uint8_t *)calloc((size_t)MLP_LAYERS * batch * MLP_WIDTH, sizeof(uint8_t));
    mlp_require(acts != NULL && reluMask != NULL, "cpu reference allocation failed");

    for (size_t i = 0; i < (size_t)batch * MLP_WIDTH; ++i) {
        acts[i] = mlp_unpack(dt, xIn[i]);
    }

    // Forward pass: 5 layers of (H * W_l + b_l) -> ReLU (stored quantized to dt between layers).
    for (uint32_t l = 0; l < MLP_LAYERS; ++l) {
        const float *hPrev = acts + (size_t)l * batch * MLP_WIDTH;
        float *hNext = acts + (size_t)(l + 1u) * batch * MLP_WIDTH;
        const uint16_t *wL = weights + (size_t)l * MLP_WIDTH * MLP_WIDTH;
        const float *bL = biases + (size_t)l * MLP_WIDTH;
        uint8_t *mL = reluMask + (size_t)l * batch * MLP_WIDTH;

        for (uint32_t r = 0; r < batch; ++r) {
            for (uint32_t c = 0; c < MLP_WIDTH; ++c) {
                float acc = bL[c];
                for (uint32_t k = 0; k < MLP_WIDTH; ++k) {
                    acc += hPrev[(size_t)r * MLP_WIDTH + k] *
                           mlp_unpack(dt, wL[(size_t)k * MLP_WIDTH + c]);
                }
                const bool pos = (acc > 0.0f);
                mL[(size_t)r * MLP_WIDTH + c] = pos ? 1u : 0u;
                const float y = pos ? acc : 0.0f;
                // Intermediate layers round-trip through dt; final layer outputs float32.
                hNext[(size_t)r * MLP_WIDTH + c] = (l + 1u < MLP_LAYERS)
                    ? mlp_unpack(dt, mlp_pack(dt, y)) : y;
            }
        }
    }
    memcpy(refOut, acts + (size_t)MLP_LAYERS * batch * MLP_WIDTH,
           (size_t)batch * MLP_WIDTH * sizeof(float));

    // Backward pass: propagate gradient dH through ReLU mask and W_l^T for layers 4..0.
    float *gCur = (float *)calloc((size_t)batch * MLP_WIDTH, sizeof(float));
    float *gPrev = (float *)calloc((size_t)batch * MLP_WIDTH, sizeof(float));
    mlp_require(gCur != NULL && gPrev != NULL, "cpu grad allocation failed");

    for (size_t i = 0; i < (size_t)batch * MLP_WIDTH; ++i) {
        gCur[i] = mlp_unpack(dt, dYIn[i]);
    }
    for (int l = (int)MLP_LAYERS - 1; l >= 0; --l) {
        const uint16_t *wL = weights + (size_t)l * MLP_WIDTH * MLP_WIDTH;
        const uint8_t *mL = reluMask + (size_t)l * batch * MLP_WIDTH;
        for (uint32_t r = 0; r < batch; ++r) {
            for (uint32_t k = 0; k < MLP_WIDTH; ++k) {
                float acc = 0.0f;
                for (uint32_t c = 0; c < MLP_WIDTH; ++c) {
                    const float masked = mL[(size_t)r * MLP_WIDTH + c]
                        ? gCur[(size_t)r * MLP_WIDTH + c] : 0.0f;
                    acc += masked * mlp_unpack(dt, wL[(size_t)k * MLP_WIDTH + c]);
                }
                gPrev[(size_t)r * MLP_WIDTH + k] = (l > 0)
                    ? mlp_unpack(dt, mlp_pack(dt, acc)) : acc;
            }
        }
        float *tmp = gCur;
        gCur = gPrev;
        gPrev = tmp;
    }
    memcpy(refGradX, gCur, (size_t)batch * MLP_WIDTH * sizeof(float));

    free(gCur);
    free(gPrev);
    free(reluMask);
    free(acts);
}

API_AVAILABLE(macos(26.0))
static id<MTLTensor> mlp_make_tensor2d(id<MTLBuffer> buf, NSUInteger offset,
                                       NSInteger dataType, uint32_t cols, uint32_t rows) {
    const NSInteger shape[] = { (NSInteger)cols, (NSInteger)rows };
    const NSInteger strides[] = { 1, (NSInteger)cols };
    MTLTensorDescriptor *desc = [MTLTensorDescriptor new];
    desc.usage = MTLTensorUsageCompute;
    desc.dataType = (MTLTensorDataType)dataType;
    desc.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shape];
    desc.strides = [[MTLTensorExtents alloc] initWithRank:2 values:strides];
    NSError *err = nil;
    id<MTLTensor> tensor = [buf newTensorWithDescriptor:desc offset:offset error:&err];
    if (!tensor) mlp_fail(err ? err.localizedDescription.UTF8String : "newTensorWithDescriptor failed");
    return tensor;
}

API_AVAILABLE(macos(26.0))
static id<MTLComputePipelineState> _Nullable mlp_compile_pipeline(
    id<MTL4Compiler> compiler, const MlpDtype *dt, NSString *kernelName, NSError **errOut) {
    MTL4LibraryDescriptor *libDesc = [MTL4LibraryDescriptor new];
    libDesc.options = [MTLCompileOptions new];
    libDesc.options.languageVersion = MTLLanguageVersion4_0;
    libDesc.source = [NSString stringWithFormat:
        @"#include <metal_tensor>\n"
        "#include <MetalPerformancePrimitives/MetalPerformancePrimitives.h>\n"
        "using namespace metal;\n"
        "using namespace mpp;\n"
        "constant uint MLP_L = %u;\n"
        "constant uint MLP_W = %u;\n"
        "constant uint MLP_TM = %u;\n"
        "kernel void fused_mlp_forward(\n"
        "    tensor<device %s, dextents<int, 2>> xIn [[buffer(0)]],\n"
        "    tensor<device %s, dextents<int, 2>> w0  [[buffer(1)]],\n"
        "    tensor<device %s, dextents<int, 2>> w1  [[buffer(2)]],\n"
        "    tensor<device %s, dextents<int, 2>> w2  [[buffer(3)]],\n"
        "    tensor<device %s, dextents<int, 2>> w3  [[buffer(4)]],\n"
        "    tensor<device %s, dextents<int, 2>> w4  [[buffer(5)]],\n"
        "    device const float *biases [[buffer(6)]],\n"
        "    tensor<device float, dextents<int, 2>> yOut [[buffer(7)]],\n"
        "    device uchar *reluMask [[buffer(8)]],\n"
        "    uint2 gid [[threadgroup_position_in_grid]],\n"
        "    uint tid [[thread_index_in_threadgroup]]) {\n"
        "    constexpr auto desc = tensor_ops::matmul2d_descriptor(MLP_TM, MLP_W, MLP_W);\n"
        "    tensor_ops::matmul2d<desc, execution_simdgroups<%u>> op;\n"
        "    threadgroup %s ping[MLP_TM * MLP_W];\n"
        "    threadgroup float accBuf[MLP_TM * MLP_W];\n"
        "    const uint rowBase = gid.y * MLP_TM;\n"
        "    auto pingT = tensor<threadgroup %s, extents<int, MLP_W, MLP_TM>, tensor_inline>(ping, extents<int, MLP_W, MLP_TM>());\n"
        "    auto accT  = tensor<threadgroup float, extents<int, MLP_W, MLP_TM>, tensor_inline>(accBuf, extents<int, MLP_W, MLP_TM>());\n"
        "    const uint elems = MLP_TM * MLP_W;\n"
        "    const uint tgThreads = %u * 32u;\n"
        "    for (uint l = 0; l < MLP_L; ++l) {\n"
        "        if (l == 0) { auto xs = xIn.slice(0, rowBase); op.run(xs, w0, accT); }\n"
        "        else if (l == 1) op.run(pingT, w1, accT);\n"
        "        else if (l == 2) op.run(pingT, w2, accT);\n"
        "        else if (l == 3) op.run(pingT, w3, accT);\n"
        "        else op.run(pingT, w4, accT);\n"
        "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "        for (uint idx = tid; idx < elems; idx += tgThreads) {\n"
        "            const uint r = idx / MLP_W;\n"
        "            const uint c = idx %% MLP_W;\n"
        "            const float v = accBuf[idx] + biases[l * MLP_W + c];\n"
        "            const uchar m = v > 0.0f ? 1 : 0;\n"
        "            const float act = m ? v : 0.0f;\n"
        "            const uint batchRows = uint(yOut.get_extent(1));\n"
        "            reluMask[(l * batchRows + (rowBase + r)) * MLP_W + c] = m;\n"
        "            if (l + 1u < MLP_L) ping[idx] = %s(act);\n"
        "            else yOut[c, rowBase + r] = act;\n"
        "        }\n"
        "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    }\n"
        "}\n"
        "kernel void fused_mlp_backward(\n"
        "    tensor<device %s, dextents<int, 2>> dYIn [[buffer(0)]],\n"
        "    tensor<device %s, dextents<int, 2>> w0   [[buffer(1)]],\n"
        "    tensor<device %s, dextents<int, 2>> w1   [[buffer(2)]],\n"
        "    tensor<device %s, dextents<int, 2>> w2   [[buffer(3)]],\n"
        "    tensor<device %s, dextents<int, 2>> w3   [[buffer(4)]],\n"
        "    tensor<device %s, dextents<int, 2>> w4   [[buffer(5)]],\n"
        "    device const uchar *reluMask [[buffer(6)]],\n"
        "    tensor<device float, dextents<int, 2>> dXOut [[buffer(7)]],\n"
        "    uint2 gid [[threadgroup_position_in_grid]],\n"
        "    uint tid [[thread_index_in_threadgroup]]) {\n"
        "    constexpr auto descT = tensor_ops::matmul2d_descriptor(\n"
        "        MLP_TM, MLP_W, MLP_W, false, true);\n"
        "    tensor_ops::matmul2d<descT, execution_simdgroups<%u>> opT;\n"
        "    threadgroup %s gTile[MLP_TM * MLP_W];\n"
        "    threadgroup float accBuf[MLP_TM * MLP_W];\n"
        "    const uint rowBase = gid.y * MLP_TM;\n"
        "    auto gT   = tensor<threadgroup %s, extents<int, MLP_W, MLP_TM>, tensor_inline>(gTile, extents<int, MLP_W, MLP_TM>());\n"
        "    auto accT = tensor<threadgroup float, extents<int, MLP_W, MLP_TM>, tensor_inline>(accBuf, extents<int, MLP_W, MLP_TM>());\n"
        "    const uint elems = MLP_TM * MLP_W;\n"
        "    const uint tgThreads = %u * 32u;\n"
        "    const uint batchRows = uint(dXOut.get_extent(1));\n"
        "    for (uint idx = tid; idx < elems; idx += tgThreads) {\n"
        "        const uint r = idx / MLP_W;\n"
        "        const uint c = idx %% MLP_W;\n"
        "        gTile[idx] = dYIn[c, rowBase + r];\n"
        "    }\n"
        "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    for (int l = int(MLP_L) - 1; l >= 0; --l) {\n"
        "        for (uint idx = tid; idx < elems; idx += tgThreads) {\n"
        "            const uint r = idx / MLP_W;\n"
        "            const uint c = idx %% MLP_W;\n"
        "            const uchar m = reluMask[(uint(l) * batchRows + (rowBase + r)) * MLP_W + c];\n"
        "            if (!m) gTile[idx] = %s(0.0f);\n"
        "        }\n"
        "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "        if (l == 4) opT.run(gT, w4, accT);\n"
        "        else if (l == 3) opT.run(gT, w3, accT);\n"
        "        else if (l == 2) opT.run(gT, w2, accT);\n"
        "        else if (l == 1) opT.run(gT, w1, accT);\n"
        "        else opT.run(gT, w0, accT);\n"
        "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "        for (uint idx = tid; idx < elems; idx += tgThreads) {\n"
        "            const uint r = idx / MLP_W;\n"
        "            const uint c = idx %% MLP_W;\n"
        "            if (l > 0) gTile[idx] = %s(accBuf[idx]);\n"
        "            else dXOut[c, rowBase + r] = accBuf[idx];\n"
        "        }\n"
        "        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        "    }\n"
        "}\n",
        MLP_LAYERS, MLP_WIDTH, MLP_TILE_M,
        dt->mslType, dt->mslType, dt->mslType, dt->mslType, dt->mslType, dt->mslType,
        MLP_SG, dt->mslType, dt->mslType, MLP_SG, dt->mslType,
        dt->mslType, dt->mslType, dt->mslType, dt->mslType, dt->mslType, dt->mslType,
        MLP_SG, dt->mslType, dt->mslType, MLP_SG, dt->mslType, dt->mslType];

    id<MTLLibrary> lib = [compiler newLibraryWithDescriptor:libDesc error:errOut];
    if (!lib) return nil;
    MTL4LibraryFunctionDescriptor *fn = [MTL4LibraryFunctionDescriptor new];
    fn.library = lib;
    fn.name = kernelName;
    MTL4ComputePipelineDescriptor *pipeDesc = [MTL4ComputePipelineDescriptor new];
    pipeDesc.computeFunctionDescriptor = fn;
    return [compiler newComputePipelineStateWithDescriptor:pipeDesc compilerTaskOptions:nil error:errOut];
}

API_AVAILABLE(macos(26.0))
static void mlp_submit_and_wait(id<MTL4CommandQueue> queue, id<MTL4CommandBuffer> cmd,
                                id<MTLSharedEvent> event, uint64_t *eventVal,
                                double *gpuSecOut) {
    id<MTL4CommandBuffer> cmds[] = { cmd };
    if (gpuSecOut) {
        *gpuSecOut = 0.0;
        MTL4CommitOptions *opts = [MTL4CommitOptions new];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block double fbSec = 0.0;
        [opts addFeedbackHandler:^(id<MTL4CommitFeedback> fb) {
            if (fb && !fb.error && fb.GPUEndTime > fb.GPUStartTime)
                fbSec = fb.GPUEndTime - fb.GPUStartTime;
            dispatch_semaphore_signal(done);
        }];
        [queue commit:cmds count:1 options:opts];
        [queue signalEvent:event value:++(*eventVal)];
        mlp_require([event waitUntilSignaledValue:*eventVal timeoutMS:30000], "event wait timeout");
        mlp_require(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
                    "feedback wait timeout");
        *gpuSecOut = fbSec;
    } else {
        [queue commit:cmds count:1];
        [queue signalEvent:event value:++(*eventVal)];
        mlp_require([event waitUntilSignaledValue:*eventVal timeoutMS:30000], "event wait timeout");
    }
}

API_AVAILABLE(macos(26.0))
static void mlp_run_dtype(id<MTLDevice> dev, id<MTL4Compiler> compiler,
                          id<MTL4CommandQueue> queue, id<MTL4CommandAllocator> alloc,
                          id<MTL4CommandBuffer> cmd, id<MTLSharedEvent> event,
                          uint64_t *eventVal, const MlpDtype *dt,
                          uint32_t batch, uint32_t iters) {
    NSError *err = nil;
    id<MTLComputePipelineState> fwdPso = mlp_compile_pipeline(compiler, dt, @"fused_mlp_forward", &err);
    mlp_require(fwdPso != nil, err ? err.localizedDescription.UTF8String : "forward compile failed");
    id<MTLComputePipelineState> bwdPso = mlp_compile_pipeline(compiler, dt, @"fused_mlp_backward", &err);
    mlp_require(bwdPso != nil, err ? err.localizedDescription.UTF8String : "backward compile failed");

    const size_t xBytes    = (size_t)batch * MLP_WIDTH * sizeof(uint16_t);
    const size_t wBytes    = (size_t)MLP_LAYERS * MLP_WIDTH * MLP_WIDTH * sizeof(uint16_t);
    const size_t bBytes    = (size_t)MLP_LAYERS * MLP_WIDTH * sizeof(float);
    const size_t outBytes  = (size_t)batch * MLP_WIDTH * sizeof(float);
    const size_t maskBytes = (size_t)MLP_LAYERS * batch * MLP_WIDTH * sizeof(uint8_t);

    id<MTLBuffer> xBuf    = [dev newBufferWithLength:xBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> dYBuf   = [dev newBufferWithLength:xBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> wBuf    = [dev newBufferWithLength:wBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> bBuf    = [dev newBufferWithLength:bBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> yBuf    = [dev newBufferWithLength:outBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> dXBuf   = [dev newBufferWithLength:outBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> maskBuf = [dev newBufferWithLength:maskBytes options:MTLResourceStorageModeShared];
    mlp_require(xBuf && dYBuf && wBuf && bBuf && yBuf && dXBuf && maskBuf, "buffer allocation failed");

    mlp_fill_weights_and_bias(dt, (uint16_t *)wBuf.contents, (float *)bBuf.contents);
    mlp_fill_inputs(dt, (uint16_t *)xBuf.contents, (uint16_t *)dYBuf.contents, batch);
    memset(yBuf.contents, 0, outBytes);
    memset(dXBuf.contents, 0, outBytes);
    memset(maskBuf.contents, 0, maskBytes);

    id<MTLTensor> xT  = mlp_make_tensor2d(xBuf, 0, dt->tensorType, MLP_WIDTH, batch);
    id<MTLTensor> dYT = mlp_make_tensor2d(dYBuf, 0, dt->tensorType, MLP_WIDTH, batch);
    id<MTLTensor> yT  = mlp_make_tensor2d(yBuf, 0, 3 /* MTLTensorDataTypeFloat32 */, MLP_WIDTH, batch);
    id<MTLTensor> dXT = mlp_make_tensor2d(dXBuf, 0, 3 /* MTLTensorDataTypeFloat32 */, MLP_WIDTH, batch);
    id<MTLTensor> wT[MLP_LAYERS];
    for (uint32_t l = 0; l < MLP_LAYERS; ++l) {
        const NSUInteger off = (NSUInteger)l * MLP_WIDTH * MLP_WIDTH * sizeof(uint16_t);
        wT[l] = mlp_make_tensor2d(wBuf, off, dt->tensorType, MLP_WIDTH, MLP_WIDTH);
    }

    MTL4ArgumentTableDescriptor *atDesc = [MTL4ArgumentTableDescriptor new];
    atDesc.maxBufferBindCount = 12;
    id<MTL4ArgumentTable> fwdArgs = [dev newArgumentTableWithDescriptor:atDesc error:&err];
    id<MTL4ArgumentTable> bwdArgs = [dev newArgumentTableWithDescriptor:atDesc error:&err];
    mlp_require(fwdArgs != nil && bwdArgs != nil, "argument table creation failed");

    [fwdArgs setResource:xT.gpuResourceID atBufferIndex:0];
    for (uint32_t l = 0; l < MLP_LAYERS; ++l)
        [fwdArgs setResource:wT[l].gpuResourceID atBufferIndex:1 + l];
    [fwdArgs setAddress:bBuf.gpuAddress atIndex:6];
    [fwdArgs setResource:yT.gpuResourceID atBufferIndex:7];
    [fwdArgs setAddress:maskBuf.gpuAddress atIndex:8];

    [bwdArgs setResource:dYT.gpuResourceID atBufferIndex:0];
    for (uint32_t l = 0; l < MLP_LAYERS; ++l)
        [bwdArgs setResource:wT[l].gpuResourceID atBufferIndex:1 + l];
    [bwdArgs setAddress:maskBuf.gpuAddress atIndex:6];
    [bwdArgs setResource:dXT.gpuResourceID atBufferIndex:7];

    const MTLSize grid = MTLSizeMake(1, batch / MLP_TILE_M, 1);
    const MTLSize tpg  = MTLSizeMake(MLP_SG * 32u, 1, 1);

    // Correctness pass (forward + backward).
    [alloc reset];
    [cmd beginCommandBufferWithAllocator:alloc];
    id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:fwdPso];
    [enc setArgumentTable:fwdArgs];
    [enc dispatchThreadgroups:grid threadsPerThreadgroup:tpg];
    [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch
                 visibilityOptions:MTL4VisibilityOptionDevice];
    [enc setComputePipelineState:bwdPso];
    [enc setArgumentTable:bwdArgs];
    [enc dispatchThreadgroups:grid threadsPerThreadgroup:tpg];
    [enc endEncoding];
    [cmd endCommandBuffer];
    mlp_submit_and_wait(queue, cmd, event, eventVal, NULL);

    float *refY  = (float *)malloc(outBytes);
    float *refDX = (float *)malloc(outBytes);
    mlp_require(refY != NULL && refDX != NULL, "cpu ref malloc failed");
    mlp_cpu_forward_backward(dt, (const uint16_t *)xBuf.contents,
                             (const uint16_t *)wBuf.contents,
                             (const float *)bBuf.contents,
                             (const uint16_t *)dYBuf.contents,
                             batch, refY, refDX);

    const float *gotY  = (const float *)yBuf.contents;
    const float *gotDX = (const float *)dXBuf.contents;
    double maxFwdErr = 0.0, maxBwdErr = 0.0;
    const double tol = dt->isBF16 ? 1e-2 : 2e-3;
    for (size_t i = 0; i < (size_t)batch * MLP_WIDTH; ++i) {
        double fe = fabs((double)gotY[i] - (double)refY[i]);
        double be = fabs((double)gotDX[i] - (double)refDX[i]);
        if (fe > maxFwdErr) maxFwdErr = fe;
        if (be > maxBwdErr) maxBwdErr = be;
    }
    free(refY);
    free(refDX);

    const bool exactPass = (maxFwdErr <= tol && maxBwdErr <= tol);
    if (!exactPass) {
        fprintf(stderr, "METAL4_FUSED_MLP_FAIL dtype=%s maxFwdErr=%.6g maxBwdErr=%.6g tol=%.6g\n",
                dt->name, maxFwdErr, maxBwdErr, tol);
        _exit(1);
    }

    // Throughput benchmark (timed iterations, reporting equivalent 1080p frame time).
    double totalSec = 0.0;
    for (uint32_t it = 0; it < iters; ++it) {
        [alloc reset];
        [cmd beginCommandBufferWithAllocator:alloc];
        id<MTL4ComputeCommandEncoder> benchEnc = [cmd computeCommandEncoder];
        [benchEnc setComputePipelineState:fwdPso];
        [benchEnc setArgumentTable:fwdArgs];
        [benchEnc dispatchThreadgroups:grid threadsPerThreadgroup:tpg];
        [benchEnc endEncoding];
        [cmd endCommandBuffer];
        double gpuSec = 0.0;
        const double t0 = mlp_now_sec();
        mlp_submit_and_wait(queue, cmd, event, eventVal, &gpuSec);
        const double wallSec = mlp_now_sec() - t0;
        totalSec += (gpuSec > 0.0) ? gpuSec : wallSec;
    }
    const double avgMs = (totalSec / (double)iters) * 1e3;
    const double eq1080pMs = avgMs * (2073600.0 / (double)batch);
    const char *path = [fwdPso respondsToSelector:@selector(rdna4MatmulPath)]
        ? [(id)fwdPso rdna4MatmulPath].UTF8String : "native";

    printf("METAL4_FUSED_MLP_PASS dtype=%s batch=%u layers=%u width=%u path=%s "
           "exact=PASS max_fwd_err=%.3g max_bwd_err=%.3g avg_ms=%.4f eq1080p_ms=%.3f\n",
           dt->name, batch, MLP_LAYERS, MLP_WIDTH, path ?: "unknown",
           maxFwdErr, maxBwdErr, avgMs, eq1080pMs);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
            puts("Usage: test-metal4-fused-mlp [--system|--reference|--bundle PATH] [--dtype bf16|fp16] [--batch N] [--iters N]");
            return 0;
        }
        if (@available(macOS 26.0, *)) {
            const char *bundlePath = NULL;
            BOOL useReference = NO;
            const char *dtypeFilter = NULL;
            uint32_t batch = 4096u;
            uint32_t iters = 8u;
            for (int i = 1; i < argc; ++i) {
                if (!strcmp(argv[i], "--system") || !strcmp(argv[i], "--reference")) {
                    useReference = YES;
                } else if (!strcmp(argv[i], "--bundle") && i + 1 < argc) {
                    bundlePath = argv[++i];
                } else if (!strcmp(argv[i], "--dtype") && i + 1 < argc) {
                    dtypeFilter = argv[++i];
                } else if (!strcmp(argv[i], "--batch") && i + 1 < argc) {
                    batch = (uint32_t)strtoul(argv[++i], NULL, 10);
                } else if (!strcmp(argv[i], "--iters") && i + 1 < argc) {
                    iters = (uint32_t)strtoul(argv[++i], NULL, 10);
                }
            }
            if (batch < MLP_TILE_M || (batch % MLP_TILE_M) != 0u) batch = 4096u;
            if (iters < 1u) iters = 1u;

            id<MTLDevice> dev = nil;
            if (useReference) {
                dev = MTLCreateSystemDefaultDevice();
            } else {
                const char *path = bundlePath ?: "/Library/GPUBundles/GarnetMetal.bundle";
                NSError *err = nil;
                NSBundle *b = [NSBundle bundleWithPath:@(path)];
                mlp_require(b != nil && [b loadAndReturnError:&err],
                            err ? err.localizedDescription.UTF8String : "bundle load failed");
                Class cls = objc_getClass("GarnetDevice");
                mlp_require(cls != Nil, "GarnetDevice class not found");
                dev = mlp_create_garnet_device(cls);
            }
            mlp_require(dev != nil, "no Metal device");

            NSError *err = nil;
            MTL4CompilerDescriptor *cDesc = [MTL4CompilerDescriptor new];
            id<MTL4Compiler> compiler = [dev newCompilerWithDescriptor:cDesc error:&err];
            id<MTL4CommandQueue> queue = [dev newMTL4CommandQueue];
            id<MTL4CommandAllocator> alloc = [dev newCommandAllocator];
            id<MTL4CommandBuffer> cmd = [dev newCommandBuffer];
            id<MTLSharedEvent> event = [dev newSharedEvent];
            mlp_require(compiler && queue && alloc && cmd && event, "Metal 4 context init failed");

            uint64_t eventVal = 0;
            for (size_t i = 0; i < sizeof(kMlpDtypes) / sizeof(kMlpDtypes[0]); ++i) {
                if (dtypeFilter && strcmp(dtypeFilter, kMlpDtypes[i].name) != 0) continue;
                mlp_run_dtype(dev, compiler, queue, alloc, cmd, event, &eventVal,
                              &kMlpDtypes[i], batch, iters);
            }
            return 0;
        }
        fprintf(stderr, "METAL4_FUSED_MLP_SKIP requires macOS 26.0+\n");
        return 0;
    }
}
