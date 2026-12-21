/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m5_bundle_live.mm - Standalone macOS live RX 9060 XT E2E test
 * for the M5 pure-native Objective-C++ GarnetMetal.bundle.
 *
 * Loads GarnetMetal.bundle exclusively via dlopen() and drives compute,
 * buffer, metallib/AIR library, pipeline, queue, command-buffer, compute
 * encoder (setBuffer offset, setBytes, dispatchThreadgroups, non-uniform
 * dispatchThreads), blit encoder (copyFromBuffer, fillBuffer, Private VRAM
 * round-trip), completedHandler, same-BO diff-offset chaining, and fail-closed
 * negative checks directly on live Garnet.kext MES 12.1 UMQ + SDMA 7.0.
 *
 * Build on macOS:
 *   clang++ -arch x86_64 -mmacosx-version-min=12.0 -std=c++20 -fobjc-arc -O2 \
 *     -Wall -Wextra -framework Foundation -framework Metal \
 *     src/garnet-metal/tests/test_native_m5_bundle_live.mm \
 *     -o gm_native_m5_bundle_live
 *
 * Run:
 *   ./gm_native_m5_bundle_live <path/to/GarnetMetal.bundle/Contents/MacOS/GarnetMetal> \
 *                             <path/to/test_m5.metallib> [path/to/raw_kernel.air]
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <vector>

@interface NSObject (GarnetM5DeviceProbe)
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor error:(NSError **)error;
+ (NSArray *)copyAllDevices;
+ (nullable id)createDefaultDeviceWithError:(NSError **)error;
+ (NSDictionary *)probeInfoWithError:(NSError **)error;
- (BOOL)isReady;
- (NSString *)name;
- (uint64_t)registryID;
- (BOOL)hasUnifiedMemory;
- (uint64_t)recommendedMaxWorkingSetSize;
- (MTLSize)maxThreadsPerThreadgroup;
- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily;
- (uint64_t)unsupportedSelectorCalls;
- (NSDictionary *)deviceInfoDictionary;
- (nullable id)newCommandQueue;
- (nullable id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (nullable id)newBufferWithBytes:(const void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options;
- (nullable id)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error;
- (nullable id)newLibraryWithURL:(NSURL *)url error:(NSError **)error;
- (nullable id)newComputePipelineStateWithFunction:(id)fn error:(NSError **)error;
- (nullable id)newComputePipelineStateWithFunction:(id)fn
                                           options:(MTLPipelineOption)options
                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                             error:(NSError **)error;
- (nullable id)newTextureWithDescriptor:(id)desc;
- (nullable id)newHeapWithDescriptor:(id)desc;
- (nullable id)newEvent;
- (nullable id)newIndirectCommandBufferWithDescriptor:(id)desc maxCommandCount:(NSUInteger)maxCount options:(NSUInteger)options;
- (nullable id)newAccelerationStructureWithDescriptor:(id)desc;
- (nullable id)newLibraryWithSource:(NSString *)source options:(id)options error:(NSError **)error;
- (nullable id)newRenderPipelineStateWithDescriptor:(id)desc error:(NSError **)error;
@end

@interface NSObject (GarnetM5Objects)
- (NSArray<NSString *> *)functionNames;
- (nullable id)newFunctionWithName:(NSString *)name;
- (MTLFunctionType)functionType;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
- (NSUInteger)threadExecutionWidth;
- (NSUInteger)staticThreadgroupMemoryLength;
- (uint64_t)gpuAddress;
- (void *)contents;
- (NSUInteger)length;
- (MTLStorageMode)storageMode;
- (nullable id)commandBuffer;
- (nullable id)computeCommandEncoder;
- (nullable id)blitCommandEncoder;
- (void)setComputePipelineState:(id)pso;
- (void)setBuffer:(id)buf offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)threads;
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)threadsPerTG;
- (void)copyFromBuffer:(id)src sourceOffset:(NSUInteger)srcOff toBuffer:(id)dst destinationOffset:(NSUInteger)dstOff size:(NSUInteger)size;
- (void)fillBuffer:(id)buf range:(NSRange)range value:(uint8_t)value;
- (void)endEncoding;
- (void)commit;
- (void)waitUntilCompleted;
- (void)addCompletedHandler:(void (^)(id))block;
- (MTLCommandBufferStatus)status;
- (nullable NSError *)error;
@end

static int fail(const char *msg) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    return 1;
}

static bool tiled_roundtrip(id<MTLDevice> device, id<MTLCommandQueue> queue,
                            MTLPixelFormat format, NSUInteger bpe, MTLSize size) {
    auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                width:512 height:512 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> src = [device newTextureWithDescriptor:td];
    id<MTLTexture> dst = [device newTextureWithDescriptor:td];
    const NSUInteger pitch = 256 * bpe, offset = 256, n = offset + pitch * size.height;
    id<MTLBuffer> input = [device newBufferWithLength:n options:MTLResourceStorageModeShared];
    id<MTLBuffer> output = [device newBufferWithLength:n options:MTLResourceStorageModeShared];
    if (!src || !dst || !input || !output) return false;
    auto *data = static_cast<uint8_t *>(input.contents);
    std::memset(data, 0xa5, n);
    std::memset(output.contents, 0xa5, n);
    for (NSUInteger y = 0; y < size.height; ++y)
        for (NSUInteger x = 0; x < size.width * bpe; ++x)
            data[offset + y * pitch + x] = static_cast<uint8_t>(x * 13 + y * 37);

    const MTLOrigin a = MTLOriginMake(16, 32, 0), b = MTLOriginMake(64, 80, 0);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
    [enc copyFromBuffer:input sourceOffset:offset sourceBytesPerRow:pitch sourceBytesPerImage:0
             sourceSize:size toTexture:src destinationSlice:0 destinationLevel:0 destinationOrigin:a];
    [enc copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:a sourceSize:size
               toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:b];
    [enc copyFromTexture:dst sourceSlice:0 sourceLevel:0 sourceOrigin:b sourceSize:size
                toBuffer:output destinationOffset:offset destinationBytesPerRow:pitch destinationBytesPerImage:0];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        std::fprintf(stderr, "tiled copy: %s\n", cb.error.localizedDescription.UTF8String);
        return false;
    }
    return std::memcmp(data, output.contents, n) == 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) {
            std::fprintf(stderr,
                         "usage: %s <GarnetMetal_dylib> <test_m5.metallib> [raw_kernel.air | --library-only]\n",
                         argv[0]);
            return 2;
        }
        const char *bundleBin = argv[1];
        const char *mtlbPath = argv[2];
        const char *rawAirPath = (argc >= 4) ? argv[3] : nullptr;

        void *handle = dlopen(bundleBin, RTLD_NOW | RTLD_LOCAL);
        if (!handle) {
            std::fprintf(stderr, "FAIL: dlopen(%s): %s\n", bundleBin, dlerror());
            return 1;
        }

        Class devCls = NSClassFromString(@"GarnetDevice");
        if (!devCls) {
            return fail("NSClassFromString(@\"GarnetDevice\") returned nil");
        }

        NSError *err = nil;
        id dev = [devCls createDefaultDeviceWithError:&err];
        if (!dev || ![dev isReady]) {
            std::fprintf(stderr, "FAIL: createDefaultDeviceWithError: %s\n",
                         err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }

        const MTLSize maxTG = [dev maxThreadsPerThreadgroup];
        std::printf("DEVICE name=\"%s\" registryID=0x%llx workingSet=%llu MiB unified=%d maxTG=(%lu,%lu,%lu) supportsMetal3=%d\n",
                    [dev name].UTF8String,
                    static_cast<unsigned long long>([dev registryID]),
                    static_cast<unsigned long long>([dev recommendedMaxWorkingSetSize] / (1024ull * 1024ull)),
                    [dev hasUnifiedMemory] ? 1 : 0,
                    static_cast<unsigned long>(maxTG.width),
                    static_cast<unsigned long>(maxTG.height),
                    static_cast<unsigned long>(maxTG.depth),
                    [dev supportsFamily:MTLGPUFamilyMetal3] ? 1 : 0);

        if ([dev hasUnifiedMemory]) return fail("discrete GPU must report hasUnifiedMemory=NO");
        id<MTLDevice> device = dev;
        if (device.supportsRaytracing) return fail("unexpected ray tracing support");
        if (device.sparseTileSizeInBytes != 65536 ||
            [device sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize16] != 16384 ||
            [device sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize64] != 65536 ||
            [device sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize256] != 0)
            return fail("unexpected sparse page sizes");
        const MTLSize tile = [device sparseTileSizeWithTextureType:MTLTextureType2D
                                                      pixelFormat:MTLPixelFormatRGBA8Unorm
                                                      sampleCount:1 sparsePageSize:MTLSparsePageSize64];
        if (tile.width != 128 || tile.height != 128 || tile.depth != 1)
            return fail("unexpected sparse tile geometry");
        if ([dev supportsFamily:MTLGPUFamilyMetal3]) return fail("must report honest supportsFamily=NO");
        if (maxTG.width == 0 || maxTG.height == 0 || maxTG.depth == 0) return fail("invalid maxTG");

        /* 1. Load .metallib via newLibraryWithURL: and newLibraryWithData: */
        NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:mtlbPath]];
        id libUrl = [dev newLibraryWithURL:url error:&err];
        if (!libUrl) {
            std::fprintf(stderr, "FAIL: newLibraryWithURL: %s\n",
                         err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        if (rawAirPath && std::strcmp(rawAirPath, "--library-only") == 0) {
            NSString *path = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:YES].percentEncodedPath;
            NSURL *local = [NSURL URLWithString:path];
            err = nil;
            id<MTLLibrary> library = [device newLibraryWithURL:local error:&err];
            if (!library || !library.functionNames.count ||
                ![library.functionNames isEqualToArray:[libUrl functionNames]])
                return fail("absolute URL path did not load the same functions");
            for (NSString *invalid in @[@"relative.metallib", [@"//localhost" stringByAppendingString:path],
                                        [path stringByAppendingString:@"?query"],
                                        [path stringByAppendingString:@"#fragment"],
                                        [path stringByAppendingString:@".missing"]]) {
                err = nil;
                if ([device newLibraryWithURL:[NSURL URLWithString:invalid] error:&err] || !err)
                    return fail("invalid library URL must return an error");
            }
            MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
            err = nil;
            if ([dev newComputePipelineStateWithDescriptor:desc error:&err] || !err)
                return fail("empty compute descriptor accepted");
            for (NSString *name in library.functionNames) {
                id<MTLFunction> fn = [library newFunctionWithName:name];
                if (fn.functionType != MTLFunctionTypeKernel) continue;
                desc.computeFunction = fn;
                desc.supportIndirectCommandBuffers = YES;
                err = nil;
                if ([dev newComputePipelineStateWithDescriptor:desc error:&err] || !err)
                    return fail("unsupported indirect pipeline accepted");
                desc.supportIndirectCommandBuffers = NO;
                desc.stageInputDescriptor.attributes[0].format = MTLAttributeFormatFloat;
                err = nil;
                if ([dev newComputePipelineStateWithDescriptor:desc error:&err] || !err)
                    return fail("unsupported stage input accepted");
                [desc.stageInputDescriptor reset];
                if (![dev newComputePipelineStateWithDescriptor:desc error:&err] || err)
                    return fail(err.localizedDescription.UTF8String ?: "basic compute descriptor failed");
                std::printf("PASS compute descriptor %s\n", name.UTF8String);
                break;
            }
            if (!desc.computeFunction) return fail("expected a compute kernel");
            std::puts("PASS library URL equivalence and five invalid inputs");
            return 0;
        }
        NSData *mtlbData = [NSData dataWithContentsOfURL:url options:0 error:&err];
        if (!mtlbData) return fail("failed to read metallib bytes");
        dispatch_data_t ddata = dispatch_data_create(
            mtlbData.bytes, mtlbData.length, dispatch_get_global_queue(0, 0),
            DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        id lib = [dev newLibraryWithData:ddata error:&err];
        if (!lib) {
            std::fprintf(stderr, "FAIL: newLibraryWithData(.metallib): %s\n",
                         err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }

        NSArray<NSString *> *fnNames = [lib functionNames];
        std::printf("METALLIB functions=%lu:", static_cast<unsigned long>(fnNames.count));
        for (NSString *n in fnNames) {
            std::printf(" %s", n.UTF8String);
        }
        std::printf("\n");

        id fnSaxpy = [lib newFunctionWithName:@"saxpy_f32"];
        id fnAdd = [lib newFunctionWithName:@"vec_add_u32"];
        if (!fnSaxpy || !fnAdd) return fail("missing saxpy_f32 or vec_add_u32 in metallib");
        if ([fnSaxpy functionType] != MTLFunctionTypeKernel) return fail("saxpy_f32 not kernel");
        if ([fnAdd functionType] != MTLFunctionTypeKernel) return fail("vec_add_u32 not kernel");

        /* Optional raw AIR bitcode library load check. */
        if (rawAirPath) {
            NSData *airData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:rawAirPath]];
            if (!airData) return fail("failed to read raw AIR file");
            dispatch_data_t airDisp = dispatch_data_create(
                airData.bytes, airData.length, dispatch_get_global_queue(0, 0),
                DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            err = nil;
            id airLib = [dev newLibraryWithData:airDisp error:&err];
            if (!airLib || [airLib functionNames].count == 0) {
                std::fprintf(stderr, "FAIL: raw AIR newLibraryWithData: %s\n",
                             err ? err.localizedDescription.UTF8String : "empty");
                return 1;
            }
            std::printf("RAW_AIR_LIB ok functions=%lu\n",
                        static_cast<unsigned long>([airLib functionNames].count));
        }

        /* 2. Compile pipelines via NativeMetal-AMD (AIR -> NIR -> ACO) */
        id psoSaxpy = [dev newComputePipelineStateWithFunction:fnSaxpy error:&err];
        if (!psoSaxpy) {
            std::fprintf(stderr, "FAIL: psoSaxpy compile: %s\n",
                         err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        id psoAdd = [dev newComputePipelineStateWithFunction:fnAdd
                                                    options:MTLPipelineOptionNone
                                                 reflection:nil
                                                      error:&err];
        if (!psoAdd) {
            std::fprintf(stderr, "FAIL: psoAdd compile: %s\n",
                         err ? err.localizedDescription.UTF8String : "nil");
            return 1;
        }
        std::printf("PSO saxpy_f32 maxTG=%lu wave=%lu lds=%lu | vec_add_u32 maxTG=%lu wave=%lu lds=%lu\n",
                    static_cast<unsigned long>([psoSaxpy maxTotalThreadsPerThreadgroup]),
                    static_cast<unsigned long>([psoSaxpy threadExecutionWidth]),
                    static_cast<unsigned long>([psoSaxpy staticThreadgroupMemoryLength]),
                    static_cast<unsigned long>([psoAdd maxTotalThreadsPerThreadgroup]),
                    static_cast<unsigned long>([psoAdd threadExecutionWidth]),
                    static_cast<unsigned long>([psoAdd staticThreadgroupMemoryLength]));

        /* Honest fail-closed reflection request check. */
        MTLAutoreleasedComputePipelineReflection refl = nil;
        err = nil;
        id badReflPso = [dev newComputePipelineStateWithFunction:fnSaxpy
                                                       options:MTLPipelineOptionBindingInfo
                                                    reflection:&refl
                                                         error:&err];
        if (badReflPso || !err || refl != nil) {
            return fail("reflection request must fail closed with UNSUPPORTED NSError");
        }

        id queue = [dev newCommandQueue];
        if (!queue) return fail("newCommandQueue returned nil");
        const MTLPixelFormat formats[] = {MTLPixelFormatR8Uint, MTLPixelFormatR16Uint,
                                          MTLPixelFormatRGBA8Unorm, MTLPixelFormatRG32Uint,
                                          MTLPixelFormatRGBA32Uint};
        NSUInteger bpe = 1;
        for (auto format : formats) {
            if (!tiled_roundtrip(device, queue, format, bpe, MTLSizeMake(128, 96, 1)) ||
                !tiled_roundtrip(device, queue, format, bpe, MTLSizeMake(123, 91, 1))) {
                std::fprintf(stderr, "failed format=%lu\n", static_cast<unsigned long>(format));
                return fail("private texture blit or padding mismatch");
            }
            bpe *= 2;
        }
        std::puts("PASS private texture upload, copy and padded readback");

        uint32_t mismatches = 0u;

        /* 3. Test A: saxpy_f32 with setBytes scalar alpha + dispatchThreadgroups + completedHandler */
        constexpr uint32_t kSaxpyN = 256u;
        std::vector<float> hx(kSaxpyN), hy(kSaxpyN);
        for (uint32_t i = 0; i < kSaxpyN; ++i) {
            hx[i] = static_cast<float>(i) * 0.5f - 10.0f;
            hy[i] = static_cast<float>(kSaxpyN - i) * 0.25f + 1.0f;
        }
        id bufX = [dev newBufferWithBytes:hx.data() length:kSaxpyN * sizeof(float) options:MTLResourceStorageModeShared];
        id bufY = [dev newBufferWithBytes:hy.data() length:kSaxpyN * sizeof(float) options:MTLResourceStorageModeShared];
        id bufOut = [dev newBufferWithLength:kSaxpyN * sizeof(float) options:MTLResourceStorageModeShared];
        if (!bufX || !bufY || !bufOut) return fail("buffer allocation failed");
        std::memset([bufOut contents], 0xEE, kSaxpyN * sizeof(float));

        float alpha = 2.5f;
        const float expectedAlpha = alpha;
        std::shared_ptr<std::atomic<int>> handlerFired = std::make_shared<std::atomic<int>>(0);

        id cbA = [queue commandBuffer];
        [cbA addCompletedHandler:^(id finished) {
            if ([(id<MTLCommandBuffer>)finished status] == MTLCommandBufferStatusCompleted) {
                handlerFired->fetch_add(1, std::memory_order_release);
            }
        }];
        id encA = [cbA computeCommandEncoder];
        [encA setComputePipelineState:psoSaxpy];
        [encA setBuffer:bufX offset:0 atIndex:0];
        [encA setBuffer:bufY offset:0 atIndex:1];
        [encA setBuffer:bufOut offset:0 atIndex:2];
        [encA setBytes:&alpha length:sizeof(alpha) atIndex:3];
        /* Mutate stack alpha immediately to prove GPU uses transient upload snapshot. */
        alpha = -9999.0f;
        [encA dispatchThreadgroups:MTLSizeMake(kSaxpyN / 64u, 1, 1)
             threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [encA endEncoding];
        [cbA commit];
        [cbA waitUntilCompleted];

        if ([(id<MTLCommandBuffer>)cbA status] != MTLCommandBufferStatusCompleted) {
            std::fprintf(stderr, "FAIL: cbA error: %s\n",
                         [cbA error] ? [cbA error].localizedDescription.UTF8String : "unknown");
            return 1;
        }
        if (handlerFired->load(std::memory_order_acquire) != 1) {
            return fail("cbA completedHandler did not fire exactly once");
        }
        const auto *outF = static_cast<const float *>([bufOut contents]);
        for (uint32_t i = 0; i < kSaxpyN; ++i) {
            const float exp = expectedAlpha * hx[i] + hy[i];
            if (std::fabs(outF[i] - exp) > 1e-5f) {
                ++mismatches;
                if (mismatches <= 4) {
                    std::fprintf(stderr, "SAXPY mismatch[%u]: got=%f exp=%f\n", i, outF[i], exp);
                }
            }
        }
        std::printf("TEST_A saxpy_f32 (setBytes+dispatchThreadgroups+handler) n=%u mismatches=%u\n",
                    kSaxpyN, mismatches);

        /* 4. Test B: vec_add_u32 with non-zero buffer offsets (256B) + ragged dispatchThreads (137) */
        constexpr uint32_t kOffBytes = 256u;
        constexpr uint32_t kRaggedN = 137u;
        constexpr uint32_t kTotalBytes = kOffBytes + (kRaggedN + 64u) * sizeof(uint32_t);
        constexpr uint32_t kSentinel = 0xDEADBEEFu;

        id uA = [dev newBufferWithLength:kTotalBytes options:MTLResourceStorageModeShared];
        id uB = [dev newBufferWithLength:kTotalBytes options:MTLResourceStorageModeShared];
        id uDst = [dev newBufferWithLength:kTotalBytes options:MTLResourceStorageModeShared];
        auto *pA = static_cast<uint32_t *>([uA contents]);
        auto *pB = static_cast<uint32_t *>([uB contents]);
        auto *pDst = static_cast<uint32_t *>([uDst contents]);
        for (uint32_t i = 0; i < kTotalBytes / 4u; ++i) {
            pA[i] = 1000u + i;
            pB[i] = 5000u + i * 3u;
            pDst[i] = kSentinel;
        }
        const uint32_t offDw = kOffBytes / 4u;
        id cbB = [queue commandBuffer];
        id encB = [cbB computeCommandEncoder];
        [encB setComputePipelineState:psoAdd];
        [encB setBuffer:uA offset:kOffBytes atIndex:0];
        [encB setBuffer:uB offset:kOffBytes atIndex:1];
        [encB setBuffer:uDst offset:kOffBytes atIndex:2];
        [encB dispatchThreads:MTLSizeMake(kRaggedN, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [encB endEncoding];
        [cbB commit];
        [cbB waitUntilCompleted];
        if ([(id<MTLCommandBuffer>)cbB status] != MTLCommandBufferStatusCompleted) {
            std::fprintf(stderr, "FAIL: cbB error: %s\n",
                         [cbB error] ? [cbB error].localizedDescription.UTF8String : "unknown");
            return 1;
        }
        uint32_t misB = 0u;
        for (uint32_t i = 0; i < kTotalBytes / 4u; ++i) {
            const uint32_t exp = (i >= offDw && i < offDw + kRaggedN)
                                     ? (pA[i] + pB[i])
                                     : kSentinel;
            if (pDst[i] != exp) {
                ++misB;
                if (misB <= 4) {
                    std::fprintf(stderr, "VECADD mismatch[dw=%u]: got=0x%x exp=0x%x\n", i, pDst[i], exp);
                }
            }
        }
        mismatches += misB;
        std::printf("TEST_B vec_add_u32 (offset=256+ragged dispatchThreads=%u) mismatches=%u\n",
                    kRaggedN, misB);

        /* 5. Test C: Blit copy (Shared -> Private -> Shared) + unaligned fillBuffer */
        constexpr uint32_t kBlitBytes = 4096u;
        id bSrc = [dev newBufferWithLength:kBlitBytes options:MTLResourceStorageModeShared];
        id bPriv = [dev newBufferWithLength:kBlitBytes options:MTLResourceStorageModePrivate];
        id bDst = [dev newBufferWithLength:kBlitBytes options:MTLResourceStorageModeShared];
        id bFill = [dev newBufferWithLength:kBlitBytes options:MTLResourceStorageModeShared];
        if ([bPriv storageMode] != MTLStorageModePrivate || [bPriv contents] != nullptr) {
            return fail("private buffer must report Private storage mode and nil contents");
        }
        auto *srcBytes = static_cast<uint8_t *>([bSrc contents]);
        auto *dstBytes = static_cast<uint8_t *>([bDst contents]);
        auto *fillBytes = static_cast<uint8_t *>([bFill contents]);
        for (uint32_t i = 0; i < kBlitBytes; ++i) {
            srcBytes[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
            dstBytes[i] = 0xAAu;
            fillBytes[i] = 0xCCu;
        }

        id cbC = [queue commandBuffer];
        id blit = [cbC blitCommandEncoder];
        [blit copyFromBuffer:bSrc sourceOffset:128 toBuffer:bPriv destinationOffset:256 size:1024];
        [blit copyFromBuffer:bPriv sourceOffset:256 toBuffer:bDst destinationOffset:512 size:1024];
        [blit fillBuffer:bFill range:NSMakeRange(17, 333) value:0x5Au];
        [blit endEncoding];
        [cbC commit];
        [cbC waitUntilCompleted];
        if ([(id<MTLCommandBuffer>)cbC status] != MTLCommandBufferStatusCompleted) {
            std::fprintf(stderr, "FAIL: cbC error: %s\n",
                         [cbC error] ? [cbC error].localizedDescription.UTF8String : "unknown");
            return 1;
        }
        uint32_t misC = 0u;
        for (uint32_t i = 0; i < kBlitBytes; ++i) {
            const uint8_t expCopy = (i >= 512u && i < 1536u) ? srcBytes[i - 512u + 128u] : 0xAAu;
            if (dstBytes[i] != expCopy) ++misC;
            const uint8_t expFill = (i >= 17u && i < 350u) ? 0x5Au : 0xCCu;
            if (fillBytes[i] != expFill) ++misC;
        }
        mismatches += misC;
        std::printf("TEST_C blit (Shared->Private->Shared copy + unaligned fill) mismatches=%u\n", misC);

        /* 6. Test D: Chained compute -> blit -> compute + same-BO diff-offset in ONE command buffer */
        constexpr uint32_t kChainN = 64u;
        id chA = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared];
        id chB = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared];
        id chMid = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared];
        auto *ca = static_cast<uint32_t *>([chA contents]);
        auto *cbuf = static_cast<uint32_t *>([chB contents]);
        auto *cm = static_cast<uint32_t *>([chMid contents]);
        for (uint32_t i = 0; i < 128u; ++i) {
            ca[i] = i + 1u;
            cbuf[i] = 10u;
            cm[i] = 0u;
        }
        id cbD = [queue commandBuffer];
        id ec1 = [cbD computeCommandEncoder];
        [ec1 setComputePipelineState:psoAdd];
        [ec1 setBuffer:chA offset:0 atIndex:0];
        [ec1 setBuffer:chB offset:0 atIndex:1];
        [ec1 setBuffer:chMid offset:0 atIndex:2];
        [ec1 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(kChainN, 1, 1)];
        /* Second dispatch reads chMid offset 0 and writes chMid offset 256 (same BO, diff offset). */
        [ec1 setBuffer:chMid offset:0 atIndex:0];
        [ec1 setBuffer:chB offset:0 atIndex:1];
        [ec1 setBuffer:chMid offset:256 atIndex:2];
        [ec1 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(kChainN, 1, 1)];
        [ec1 endEncoding];

        id blD = [cbD blitCommandEncoder];
        [blD copyFromBuffer:chMid sourceOffset:256 toBuffer:chA destinationOffset:256 size:256];
        [blD endEncoding];
        [cbD commit];
        [cbD waitUntilCompleted];
        if ([(id<MTLCommandBuffer>)cbD status] != MTLCommandBufferStatusCompleted) {
            std::fprintf(stderr, "FAIL: cbD error: %s\n",
                         [cbD error] ? [cbD error].localizedDescription.UTF8String : "unknown");
            return 1;
        }
        uint32_t misD = 0u;
        for (uint32_t i = 0; i < kChainN; ++i) {
            const uint32_t exp = (i + 1u) + 10u + 10u;
            if (ca[64u + i] != exp) ++misD;
        }
        mismatches += misD;
        std::printf("TEST_D chained (same-BO diff-offset compute + blit) mismatches=%u\n", misD);

        /* 7. Fail-closed negative checks (remaining unimplemented selectors) */
        const uint64_t unsupBefore = [dev unsupportedSelectorCalls];
        id badIcb = [dev newIndirectCommandBufferWithDescriptor:(id)[NSObject new] maxCommandCount:1 options:0];
        id badAs = [dev newAccelerationStructureWithDescriptor:(id)[NSObject new]];
        const uint64_t unsupAfter = [dev unsupportedSelectorCalls];
        if (badIcb || badAs || (unsupAfter - unsupBefore) != 2ull) {
            return fail("unsupported selector fail-closed/telemetry check failed");
        }
        /* Implemented runtime MSL compiler must fail closed on invalid syntax. */
        err = nil;
        id badSrcLib = [dev newLibraryWithSource:@"kernel void broken( {" options:nil error:&err];
        if (badSrcLib || !err) {
            return fail("invalid MSL source must fail closed with non-nil NSError");
        }
        /* Implemented heap factory must reject invalid descriptor classes cleanly. */
        if ([dev newHeapWithDescriptor:(id)[NSObject new]] != nil) {
            return fail("invalid descriptor passed to newHeapWithDescriptor must fail closed");
        }
        /* Implemented selectors must still reject invalid descriptor classes cleanly. */
        NSError *rErr = nil;
        id badTex = [dev newTextureWithDescriptor:(id)[NSObject new]];
        id badRps = [dev newRenderPipelineStateWithDescriptor:(id)[NSObject new] error:&rErr];
        if (badTex || badRps || !rErr) {
            return fail("invalid descriptor passed to texture/render factory must fail closed");
        }
        if ([dev newBufferWithLength:0 options:0] != nil) {
            return fail("zero-length buffer must fail closed");
        }
        const uint8_t spvPoison[4] = {0x03u, 0x02u, 0x23u, 0x07u};
        dispatch_data_t spvData = dispatch_data_create(
            spvPoison, sizeof(spvPoison), dispatch_get_global_queue(0, 0),
            DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        err = nil;
        if ([dev newLibraryWithData:spvData error:&err] != nil || !err) {
            return fail("SPIR-V poison payload must fail closed");
        }
        /* OOB buffer offset -> command buffer error */
        id cbErr1 = [queue commandBuffer];
        id eErr1 = [cbErr1 computeCommandEncoder];
        [eErr1 setBuffer:bufX offset:999999 atIndex:0];
        [eErr1 endEncoding];
        [cbErr1 commit];
        [cbErr1 waitUntilCompleted];
        if ([(id<MTLCommandBuffer>)cbErr1 status] != MTLCommandBufferStatusError || ![cbErr1 error]) {
            return fail("OOB setBuffer offset must fail command buffer");
        }
        /* Overlapping copyFromBuffer -> command buffer error */
        id cbErr2 = [queue commandBuffer];
        id bErr2 = [cbErr2 blitCommandEncoder];
        [bErr2 copyFromBuffer:chA sourceOffset:0 toBuffer:chA destinationOffset:16 size:64];
        [bErr2 endEncoding];
        [cbErr2 commit];
        [cbErr2 waitUntilCompleted];
        if ([(id<MTLCommandBuffer>)cbErr2 status] != MTLCommandBufferStatusError || ![cbErr2 error]) {
            return fail("overlapping copyFromBuffer must fail command buffer");
        }
        /* Commit while encoder still active -> command buffer error */
        id cbErr3 = [queue commandBuffer];
        id eErr3 = [cbErr3 computeCommandEncoder];
        (void)eErr3;
        [cbErr3 commit];
        [cbErr3 waitUntilCompleted];
        if ([(id<MTLCommandBuffer>)cbErr3 status] != MTLCommandBufferStatusError || ![cbErr3 error]) {
            return fail("commit with active encoder must fail command buffer");
        }
        std::printf("NEGATIVE_CHECKS ok unsupportedCalls=%llu\n",
                    static_cast<unsigned long long>(unsupAfter));

        /* 8. Lifetime check: drop GarnetDevice before releasing buffers/queue. */
        dev = nil;
        psoSaxpy = nil;
        psoAdd = nil;
        fnSaxpy = nil;
        fnAdd = nil;
        lib = nil;
        libUrl = nil;
        bufX = nil;
        bufY = nil;
        bufOut = nil;
        uA = nil; uB = nil; uDst = nil;
        bSrc = nil; bPriv = nil; bDst = nil; bFill = nil;
        chA = nil; chB = nil; chMid = nil;
        queue = nil;

        std::printf("M5_BUNDLE_LIVE_RESULT mismatches=%u status=%s\n",
                    mismatches, (mismatches == 0u) ? "PASS" : "FAIL");
        return (mismatches == 0u) ? 0 : 1;
    }
}
