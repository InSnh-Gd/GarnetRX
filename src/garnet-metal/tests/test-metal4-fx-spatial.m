// Live verification for stock Apple MTL4FXSpatialScaler on Metal 4 command buffers.
// Build via: bash src/garnet-metal/tests/run-metal-test.sh --metalfx --build-only metal4-fx-spatial <out>
// Run:       GARNET_METAL4=1 <out>/test-metal4-fx-spatial [/path/to/GarnetMetal.bundle|--reference|--system]
// For a paired classic Metal run, append --classic FILE to both commands.
// Run --reference first to create FILE, then use the same file with a bundle.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4CommitFeedback.h>
#import <Metal/MTL4Compiler.h>
#import <Metal/MTL4ComputeCommandEncoder.h>
#import <MetalFX/MetalFX.h>
#import <MetalFX/MTL4FXSpatialScaler.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

@interface NSObject (GarnetMetal4FXAccelInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static void failf(const char *msg) __attribute__((noreturn));
static void failf(const char *msg) {
    fprintf(stderr, "MTL4FX_SPATIAL_FAIL %s\n", msg);
    _exit(1);
}

static void require(BOOL cond, const char *msg) {
    if (!cond) failf(msg);
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec * 1e-6;
}

static void eval_pattern(float u, float v, BOOL hdr, float outRgb[3]) {
    float r = 0.15f + 0.70f * u;
    float g = 0.15f + 0.70f * v;
    float b = 0.20f + 0.55f * (0.5f + 0.5f * sinf((u + v) * 6.2831853f));
    if (u > 0.25f && u < 0.75f && v > 0.25f && v < 0.75f) {
        int band = ((int)floorf(u * 16.0f) + (int)floorf(v * 16.0f)) & 1;
        if (band) {
            r = 0.85f; g = 0.30f; b = 0.20f;
        } else {
            r = 0.20f; g = 0.75f; b = 0.85f;
        }
    }
    if (hdr) {
        float dx = u - 0.5f, dy = v - 0.5f;
        if (dx * dx + dy * dy < 0.015f) {
            r = 2.2f; g = 1.8f; b = 1.5f;
        }
    }
    outRgb[0] = r;
    outRgb[1] = g;
    outRgb[2] = b;
}

static size_t bytes_per_pixel(MTLPixelFormat fmt) {
    return fmt == MTLPixelFormatRGBA16Float ? 8u : 4u;
}

static void pack_pixel(MTLPixelFormat fmt, uint8_t *dst, const float rgb[3]) {
    if (fmt == MTLPixelFormatRGBA16Float) {
        _Float16 h[4] = {rgb[0], rgb[1], rgb[2], 1.0f};
        memcpy(dst, h, sizeof(h));
    } else if (fmt == MTLPixelFormatRGB10A2Unorm) {
        uint32_t r = (uint32_t)(fminf(fmaxf(rgb[0], 0.0f), 1.0f) * 1023.0f + 0.5f);
        uint32_t g = (uint32_t)(fminf(fmaxf(rgb[1], 0.0f), 1.0f) * 1023.0f + 0.5f);
        uint32_t b = (uint32_t)(fminf(fmaxf(rgb[2], 0.0f), 1.0f) * 1023.0f + 0.5f);
        uint32_t packed = (r & 0x3ffu) | ((g & 0x3ffu) << 10) | ((b & 0x3ffu) << 20) | (3u << 30);
        memcpy(dst, &packed, sizeof(packed));
    } else {
        dst[0] = (uint8_t)(fminf(fmaxf(rgb[2], 0.0f), 1.0f) * 255.0f + 0.5f);
        dst[1] = (uint8_t)(fminf(fmaxf(rgb[1], 0.0f), 1.0f) * 255.0f + 0.5f);
        dst[2] = (uint8_t)(fminf(fmaxf(rgb[0], 0.0f), 1.0f) * 255.0f + 0.5f);
        dst[3] = 255u;
    }
}

static void unpack_pixel(MTLPixelFormat fmt, const uint8_t *src, float rgb[3]) {
    if (fmt == MTLPixelFormatRGBA16Float) {
        _Float16 h[4];
        memcpy(h, src, sizeof(h));
        rgb[0] = h[0];
        rgb[1] = h[1];
        rgb[2] = h[2];
    } else if (fmt == MTLPixelFormatRGB10A2Unorm) {
        uint32_t packed = 0;
        memcpy(&packed, src, sizeof(packed));
        rgb[0] = (float)(packed & 0x3ffu) / 1023.0f;
        rgb[1] = (float)((packed >> 10) & 0x3ffu) / 1023.0f;
        rgb[2] = (float)((packed >> 20) & 0x3ffu) / 1023.0f;
    } else {
        rgb[0] = (float)src[2] / 255.0f;
        rgb[1] = (float)src[1] / 255.0f;
        rgb[2] = (float)src[0] / 255.0f;
    }
}

static id<MTLDevice> create_garnet_device(Class cls) {
    id<MTLDevice> dev = nil;
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (iokit) {
        typedef void *(*io_matching_fn)(const char *);
        typedef uint32_t (*io_get_svc_fn)(uint32_t, void *);
        typedef int (*io_rel_fn)(uint32_t);
        io_matching_fn matchFn = (io_matching_fn)dlsym(iokit, "IOServiceMatching");
        io_get_svc_fn getSvcFn = (io_get_svc_fn)dlsym(iokit, "IOServiceGetMatchingService");
        io_rel_fn relFn = (io_rel_fn)dlsym(iokit, "IOObjectRelease");
        if (matchFn && getSvcFn) {
            void *matching = matchFn("GarnetAccelerator");
            uint32_t port = matching ? getSvcFn(0u, matching) : 0u;
            if (port) {
                if ([cls instancesRespondToSelector:@selector(initWithAcceleratorPort:)])
                    dev = [[cls alloc] initWithAcceleratorPort:port];
                if (relFn) relFn(port);
            }
        }
    }
    if (!dev) {
        dev = [[cls alloc] init];
        if (dev && [dev respondsToSelector:sel_registerName("initLimits")])
            ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
    }
    return dev;
}

static id<MTLTexture> make_private_tex(id<MTLDevice> dev, MTLPixelFormat fmt, NSUInteger w, NSUInteger h, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = usage;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:d];
    require(tex != nil, "newTextureWithDescriptor failed");
    return tex;
}

static void run_spatial_case(id<MTLDevice> device, id<MTLCommandQueue> classicQueue,
                             FILE *frames, BOOL reference, id<MTL4Compiler> compiler, id<MTL4CommandQueue> queue,
                             id<MTL4CommandAllocator> allocator, id<MTL4CommandBuffer> cmd,
                             id<MTLSharedEvent> event, id<MTLFence> fence, uint64_t *eventVal,
                             const char *name, MTLPixelFormat fmt, MTLFXSpatialScalerColorProcessingMode mode,
                             NSUInteger inW, NSUInteger inH, NSUInteger contentW, NSUInteger contentH,
                             NSUInteger outW, NSUInteger outH, BOOL hdr) API_AVAILABLE(macos(26.0)) {
    MTLFXSpatialScalerDescriptor *desc = [MTLFXSpatialScalerDescriptor new];
    desc.inputWidth = inW;
    desc.inputHeight = inH;
    desc.outputWidth = outW;
    desc.outputHeight = outH;
    desc.colorTextureFormat = fmt;
    desc.outputTextureFormat = fmt;
    desc.colorProcessingMode = mode;

    id<MTLFXSpatialScalerBase> scaler;
    if (classicQueue) scaler = [desc newSpatialScalerWithDevice:device];
    else scaler = [desc newSpatialScalerWithDevice:device compiler:compiler];
    require(scaler != nil, "spatial scaler creation failed");

    const size_t bpp = bytes_per_pixel(fmt);
    const NSUInteger inRow = ((inW * bpp + 255u) & ~255u);
    const NSUInteger outRow = ((outW * bpp + 255u) & ~255u);
    id<MTLBuffer> upload = [device newBufferWithLength:inRow * inH options:MTLResourceStorageModeShared];
    id<MTLBuffer> readback = [device newBufferWithLength:outRow * outH options:MTLResourceStorageModeShared];
    id<MTLTexture> inTex = make_private_tex(device, fmt, inW, inH, scaler.colorTextureUsage | MTLTextureUsageShaderRead);
    id<MTLTexture> outTex = make_private_tex(device, fmt, outW, outH, scaler.outputTextureUsage | MTLTextureUsageShaderRead);
    require(upload && readback, "staging buffer allocation failed");

    uint8_t *inPtr = upload.contents;
    memset(inPtr, 0, inRow * inH);
    for (NSUInteger y = 0; y < contentH; ++y) {
        for (NSUInteger x = 0; x < contentW; ++x) {
            float rgb[3];
            eval_pattern(((float)x + 0.5f) / (float)contentW, ((float)y + 0.5f) / (float)contentH, hdr, rgb);
            pack_pixel(fmt, inPtr + y * inRow + x * bpp, rgb);
        }
    }
    memset(readback.contents, 0, outRow * outH);

    scaler.colorTexture = inTex;
    scaler.outputTexture = outTex;
    scaler.inputContentWidth = contentW;
    scaler.inputContentHeight = contentH;
    scaler.fence = fence;

    __block double gpuMs = 0.0;
    double hostMs;
    if (classicQueue) {
        id<MTLCommandBuffer> cb = [classicQueue commandBuffer];
        id<MTLBlitCommandEncoder> pre = [cb blitCommandEncoder];
        require(pre != nil, "upload encoder unavailable");
        [pre copyFromBuffer:upload sourceOffset:0 sourceBytesPerRow:inRow sourceBytesPerImage:inRow * inH
                 sourceSize:MTLSizeMake(inW, inH, 1)
                  toTexture:inTex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [pre updateFence:fence];
        [pre endEncoding];
        [(id<MTLFXSpatialScaler>)scaler encodeToCommandBuffer:cb];
        id<MTLBlitCommandEncoder> post = [cb blitCommandEncoder];
        require(post != nil, "readback encoder unavailable");
        [post copyFromTexture:outTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(outW, outH, 1)
                     toBuffer:readback destinationOffset:0 destinationBytesPerRow:outRow destinationBytesPerImage:outRow * outH];
        [post endEncoding];
        const double start = now_ms();
        [cb commit];
        [cb waitUntilCompleted];
        hostMs = now_ms() - start;
        if (cb.error) NSLog(@"%@", cb.error);
        require(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "classic command failed");
    } else {
        MTL4CommitOptions *opts = [MTL4CommitOptions new];
        dispatch_semaphore_t fbSem = dispatch_semaphore_create(0);
        __block NSError *fbErr = nil;
        [opts addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
            fbErr = feedback.error;
            if (feedback && !feedback.error && feedback.GPUEndTime >= feedback.GPUStartTime)
                gpuMs = (feedback.GPUEndTime - feedback.GPUStartTime) * 1e3;
            dispatch_semaphore_signal(fbSem);
        }];

        [cmd beginCommandBufferWithAllocator:allocator];
        id<MTL4ComputeCommandEncoder> pre = [cmd computeCommandEncoder];
        require(pre != nil, "pre computeCommandEncoder failed");
        [pre copyFromBuffer:upload sourceOffset:0 sourceBytesPerRow:inRow sourceBytesPerImage:inRow * inH
                 sourceSize:MTLSizeMake(inW, inH, 1)
                  toTexture:inTex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [pre updateFence:fence afterEncoderStages:MTLStageBlit];
        [pre endEncoding];

        [(id<MTL4FXSpatialScaler>)scaler encodeToCommandBuffer:cmd];

        id<MTL4ComputeCommandEncoder> post = [cmd computeCommandEncoder];
        require(post != nil, "post computeCommandEncoder failed");
        [post barrierAfterQueueStages:MTLStageAll beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
        [post copyFromTexture:outTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(outW, outH, 1)
                     toBuffer:readback destinationOffset:0 destinationBytesPerRow:outRow destinationBytesPerImage:outRow * outH];
        [post endEncoding];
        [cmd endCommandBuffer];

        const double t0 = now_ms();
        id<MTL4CommandBuffer> batch[] = {cmd};
        [queue commit:batch count:1 options:opts];
        const uint64_t next = ++(*eventVal);
        [queue signalEvent:event value:next];
        require([event waitUntilSignaledValue:next timeoutMS:10000], "MTLSharedEvent wait timed out");
        hostMs = now_ms() - t0;
        require(dispatch_semaphore_wait(fbSem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
                "MTL4CommitFeedback timed out");
        require(!fbErr, "MTL4CommitFeedback reported error");
        [allocator reset];
    }

    const uint8_t *outPtr = readback.contents;
    size_t nonZero = 0, interiorCount = 0;
    double mse = 0.0;
    float maxCh = 0.0f;
    double squaredError = 0, maxError = 0;
    const size_t rowSize = outW * bpp;
    NSMutableData *row = frames && !reference ? [NSMutableData dataWithLength:rowSize] : nil;
    for (NSUInteger y = 0; y < outH; ++y) {
        if (frames && reference)
            require(fwrite(outPtr + y * outRow, 1, rowSize, frames) == rowSize, "reference write failed");
        if (frames && !reference)
            require(row && fread(row.mutableBytes, 1, rowSize, frames) == rowSize, "truncated reference frame");
        for (NSUInteger x = 0; x < outW; ++x) {
            float got[3];
            unpack_pixel(fmt, outPtr + y * outRow + x * bpp, got);
            require(isfinite(got[0]) && isfinite(got[1]) && isfinite(got[2]), "non-finite pixel in Metal4FX output");
            if (row) {
                float expected[3];
                unpack_pixel(fmt, (const uint8_t *)row.bytes + x * bpp, expected);
                for (unsigned c = 0; c < 3; ++c) {
                    require(isfinite(expected[c]), "non-finite reference");
                    const double delta = got[c] - expected[c];
                    squaredError += delta * delta;
                    maxError = fmax(maxError, fabs(delta));
                }
            }
            if (got[0] > 0.01f || got[1] > 0.01f || got[2] > 0.01f) ++nonZero;
            if (got[0] > maxCh) maxCh = got[0];
            if (got[1] > maxCh) maxCh = got[1];
            if (got[2] > maxCh) maxCh = got[2];
            if (x >= 4 && x + 4 < outW && y >= 4 && y + 4 < outH) {
                float ref[3];
                eval_pattern(((float)x + 0.5f) / (float)outW, ((float)y + 0.5f) / (float)outH, hdr, ref);
                for (int c = 0; c < 3; ++c) {
                    double d = (double)got[c] - (double)ref[c];
                    mse += d * d;
                }
                ++interiorCount;
            }
        }
    }
    mse /= (double)(interiorCount * 3u);
    const double peak = hdr ? 2.2 : 1.0;
    const double psnr = mse > 1e-12 ? 10.0 * log10((peak * peak) / mse) : 99.0;
    require(nonZero > (outW * outH) / 2u, "spatial output unexpectedly dark");
    if (hdr) require(maxCh > 1.1f, "spatial HDR mode clamped specular peak");
    require(psnr >= 12.0, "spatial PSNR below floor");
    if (row) {
        const double rms = sqrt(squaredError / (3.0 * outW * outH));
        printf("SPATIAL_DIFF case=%s pixels=%lu rms=%.7f max_abs=%.7f\n",
               name, (unsigned long)(outW * outH), rms, maxError);
        // Enforce both a full-frame error budget and a per-channel outlier limit.
        require(rms <= 0.005 * peak && maxError <= 0.05 * peak, "spatial reference mismatch");
    }
    if (classicQueue) {
        printf("SPATIAL_CLASSIC_PASS case=%s %lux%lu->%lux%lu max=%.3f psnr=%.2f dB host=%.3f ms\n",
               name, (unsigned long)contentW, (unsigned long)contentH, (unsigned long)outW, (unsigned long)outH,
               (double)maxCh, psnr, hostMs);
    } else {
        printf("MTL4FX_SPATIAL_PASS case=%s %lux%lu->%lux%lu nonzero=%zu max=%.3f psnr=%.2f dB gpu=%.3f ms host=%.3f ms\n",
               name, (unsigned long)contentW, (unsigned long)contentH, (unsigned long)outW, (unsigned long)outH,
               nonZero, (double)maxCh, psnr, gpuMs, hostMs);
    }
}

int main(int argc, const char **argv) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            setvbuf(stdout, NULL, _IONBF, 0);
            const BOOL classic = argc == 4 && !strcmp(argv[2], "--classic");
            if (argc > 2 && !classic) {
                fprintf(stderr, "Usage: %s [/path/to/GarnetMetal.bundle|--reference|--system] [--classic FILE]\n", argv[0]);
                return 2;
            }
            const BOOL reference = (argc >= 2 && strcmp(argv[1], "--reference") == 0);
            const BOOL useSystem = (argc == 1 || strcmp(argv[1], "--system") == 0);
            if (!classic) setenv("GARNET_METAL4", "1", 1);
            if (geteuid() == 0 && (getenv("GARNET_ALLOW") || getenv("RDNA4M_ALLOW")))
                setenv("GARNET_TEST_INPROC", "1", 0);

            id<MTLDevice> device = nil;
            if (reference || useSystem) {
                device = MTLCreateSystemDefaultDevice();
            } else {
                NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
                NSError *loadErr = nil;
                require(bundle && [bundle loadAndReturnError:&loadErr], "failed to load GarnetMetal.bundle");
                Class cls = [bundle classNamed:@"GarnetDevice"];
                require(cls != Nil, "GarnetDevice class missing");
                device = create_garnet_device(cls);
            }
            require(device != nil, "failed to acquire MTLDevice");
            printf("MTL4FX_DEVICE name=%s metal4=%d apple1=%d metal4fx=%d\n",
                   device.name.UTF8String ?: "?",
                   [device supportsFamily:MTLGPUFamilyMetal4] ? 1 : 0,
                   [device supportsFamily:MTLGPUFamilyApple1] ? 1 : 0,
                   [MTLFXSpatialScalerDescriptor supportsMetal4FX:device] ? 1 : 0);
            if (!classic) require([device supportsFamily:MTLGPUFamilyMetal4], "device lacks MTLGPUFamilyMetal4");
            if (!reference) require(![device supportsFamily:MTLGPUFamilyApple1], "discrete Garnet device must not advertise Apple1");
            if (!classic)
                require([device respondsToSelector:@selector(newResidencySetWithDescriptor:error:)],
                        "missing Metal 4 residency set support");
            if (classic) require([MTLFXSpatialScalerDescriptor supportsDevice:device], "spatial scaler unsupported");
            else require([MTLFXSpatialScalerDescriptor supportsMetal4FX:device], "supportsMetal4FX: returned NO");
            FILE *frames = classic ? fopen(argv[3], reference ? "wbx" : "rb") : NULL;
            require(!classic || frames, "cannot open spatial reference frames");
            id<MTLCommandQueue> classicQueue = classic ? [device newCommandQueue] : nil;

            NSError *error = nil;
            id<MTL4Compiler> compiler = classic ? nil : [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
            id<MTL4CommandQueue> queue = classic ? nil : [device newMTL4CommandQueue];
            id<MTL4CommandAllocator> allocator = classic ? nil : [device newCommandAllocator];
            id<MTL4CommandBuffer> cmd = classic ? nil : [device newCommandBuffer];
            id<MTLSharedEvent> event = classic ? nil : [device newSharedEvent];
            id<MTLFence> fence = [device newFence];
            require(fence && (classic ? classicQueue != nil : (compiler && queue && allocator && cmd && event)), "queue creation failed");

            uint64_t eventVal = 0;
            struct {
                const char *name;
                MTLPixelFormat fmt;
                MTLFXSpatialScalerColorProcessingMode mode;
                BOOL hdr;
            } cases[] = {
                {"BGRA8_Perceptual", MTLPixelFormatBGRA8Unorm, MTLFXSpatialScalerColorProcessingModePerceptual, NO},
                {"BGRA8_Linear", MTLPixelFormatBGRA8Unorm, MTLFXSpatialScalerColorProcessingModeLinear, NO},
                {"RGBA16F_Linear", MTLPixelFormatRGBA16Float, MTLFXSpatialScalerColorProcessingModeLinear, NO},
                {"RGBA16F_HDR", MTLPixelFormatRGBA16Float, MTLFXSpatialScalerColorProcessingModeHDR, YES},
                {"RGB10A2_Perceptual", MTLPixelFormatRGB10A2Unorm, MTLFXSpatialScalerColorProcessingModePerceptual, NO},
                {"RGB10A2_Linear", MTLPixelFormatRGB10A2Unorm, MTLFXSpatialScalerColorProcessingModeLinear, NO},
            };
            for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
                run_spatial_case(device, classicQueue, frames, reference, compiler, queue, allocator, cmd, event, fence, &eventVal,
                                 cases[i].name, cases[i].fmt, cases[i].mode,
                                 160, 90, 160, 90, 320, 180, cases[i].hdr);
            }
            run_spatial_case(device, classicQueue, frames, reference, compiler, queue, allocator, cmd, event, fence, &eventVal,
                             "RGBA16F_DynamicFull", MTLPixelFormatRGBA16Float, MTLFXSpatialScalerColorProcessingModeLinear,
                             256, 144, 256, 144, 512, 288, NO);
            run_spatial_case(device, classicQueue, frames, reference, compiler, queue, allocator, cmd, event, fence, &eventVal,
                             "RGBA16F_DynamicCrop", MTLPixelFormatRGBA16Float, MTLFXSpatialScalerColorProcessingModeLinear,
                             256, 144, 192, 108, 512, 288, NO);
            if (frames) {
                if (!reference) require(fgetc(frames) == EOF && !ferror(frames), "bad reference frame length");
                require(fclose(frames) == 0, "closing spatial reference failed");
            }
            puts(classic ? "SPATIAL_CLASSIC_ALL_PASS" : "MTL4FX_SPATIAL_ALL_PASS");
            return 0;
        }
    }
    fprintf(stderr, "MTL4FX_SPATIAL_SKIP requires macOS 26\n");
    return 77;
}
