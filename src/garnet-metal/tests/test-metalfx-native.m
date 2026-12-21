#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

@interface NSObject (GarnetFXNativeInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
- (NSDictionary *)deviceInfoDictionary;
@end

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t frame;
    uint32_t flags;
    float jitterX;
    float jitterY;
    float vx;
    float vy;
    float mvScaleX;
    float mvScaleY;
    float exposureScale;
    float pad;
} FXSceneParams;

static void failf(const char *msg) __attribute__((noreturn));
static void failf(const char *msg) {
    fprintf(stderr, "METALFX_NATIVE_FAIL: %s\n", msg);
    exit(1);
}

static void require(BOOL cond, const char *msg) {
    if (!cond) failf(msg);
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

static float halton(uint32_t index, uint32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    uint32_t i = index;
    while (i > 0) {
        f /= (float)base;
        r += f * (float)(i % base);
        i /= base;
    }
    return r - 0.5f;
}

static float half_to_float(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (uint32_t)(h >> 10) & 0x1fu;
    uint32_t mant = (uint32_t)(h & 0x03ffu);
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            exp = 127 - 14;
            while ((mant & 0x0400u) == 0) {
                mant <<= 1;
                --exp;
            }
            mant &= 0x03ffu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
    }
    float out = 0.0f;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static void finish_cb(id<MTLCommandBuffer> cb, const char *tag) {
    require(cb != nil, tag);
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
        fprintf(stderr, "METALFX_NATIVE_FAIL: %s status=%lu err=%s\n",
                tag, (unsigned long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "(none)");
        exit(1);
    }
}

static id<MTLTexture> make_tex(id<MTLDevice> device, MTLPixelFormat fmt, NSUInteger w, NSUInteger h, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModePrivate;
    d.usage = usage;
    id<MTLTexture> t = [device newTextureWithDescriptor:d];
    require(t != nil, "newTextureWithDescriptor failed");
    return t;
}

static size_t format_bpp(MTLPixelFormat fmt) {
    switch (fmt) {
        case MTLPixelFormatBGRA8Unorm:
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGB10A2Unorm:
            return 4;
        case MTLPixelFormatRGBA16Float:
            return 8;
        default:
            failf("unsupported readback format");
    }
}

static float *readback_rgb(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLTexture> tex,
                           float *outMaxChannel, size_t *outNonZero) {
    const NSUInteger w = tex.width, h = tex.height;
    const size_t bpp = format_bpp(tex.pixelFormat);
    const size_t rowBytes = ((w * bpp) + 255u) & ~255u;
    id<MTLBuffer> staging = [device newBufferWithLength:rowBytes * h options:MTLResourceStorageModeShared];
    require(staging != nil, "staging buffer allocation failed");
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    require(blit != nil, "blit encoder failed");
    [blit copyFromTexture:tex
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, 1)
                 toBuffer:staging
        destinationOffset:0
   destinationBytesPerRow:rowBytes
 destinationBytesPerImage:rowBytes * h];
    [blit endEncoding];
    finish_cb(cb, "readback blit");

    float *rgb = calloc((size_t)w * (size_t)h * 3u, sizeof(float));
    require(rgb != NULL, "calloc rgb failed");
    const uint8_t *base = (const uint8_t *)staging.contents;
    float maxCh = -1e30f;
    size_t nonZero = 0;
    for (NSUInteger y = 0; y < h; ++y) {
        const uint8_t *row = base + y * rowBytes;
        for (NSUInteger x = 0; x < w; ++x) {
            float r = 0.0f, g = 0.0f, b = 0.0f;
            if (tex.pixelFormat == MTLPixelFormatBGRA8Unorm) {
                const uint8_t *p = row + x * 4;
                b = (float)p[0] / 255.0f;
                g = (float)p[1] / 255.0f;
                r = (float)p[2] / 255.0f;
            } else if (tex.pixelFormat == MTLPixelFormatRGB10A2Unorm) {
                uint32_t v = 0;
                memcpy(&v, row + x * 4, sizeof(v));
                r = (float)(v & 0x3ffu) / 1023.0f;
                g = (float)((v >> 10) & 0x3ffu) / 1023.0f;
                b = (float)((v >> 20) & 0x3ffu) / 1023.0f;
            } else if (tex.pixelFormat == MTLPixelFormatRGBA16Float) {
                const uint16_t *p = (const uint16_t *)(row + x * 8);
                r = half_to_float(p[0]);
                g = half_to_float(p[1]);
                b = half_to_float(p[2]);
            }
            require(isfinite(r) && isfinite(g) && isfinite(b), "non-finite pixel in MetalFX output");
            if (r > maxCh) maxCh = r;
            if (g > maxCh) maxCh = g;
            if (b > maxCh) maxCh = b;
            if (fabsf(r) > 1e-4f || fabsf(g) > 1e-4f || fabsf(b) > 1e-4f) ++nonZero;
            size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3u;
            rgb[idx + 0] = r;
            rgb[idx + 1] = g;
            rgb[idx + 2] = b;
        }
    }
    if (outMaxChannel) *outMaxChannel = maxCh;
    if (outNonZero) *outNonZero = nonZero;
    return rgb;
}

static double interior_psnr(const float *a, const float *b, NSUInteger w, NSUInteger h, double peak) {
    const NSUInteger pad = 4;
    double sum = 0.0;
    size_t count = 0;
    for (NSUInteger y = pad; y + pad < h; ++y) {
        for (NSUInteger x = pad; x + pad < w; ++x) {
            size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3u;
            for (int c = 0; c < 3; ++c) {
                double d = (double)a[idx + (size_t)c] - (double)b[idx + (size_t)c];
                sum += d * d;
                ++count;
            }
        }
    }
    double mse = count ? (sum / (double)count) : 0.0;
    if (mse < 1e-12) return 99.0;
    return 10.0 * log10((peak * peak) / mse);
}

static NSString *scene_msl_source(void) {
    return @""
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct FXSceneParams {\n"
    "    uint width, height, frame, flags;\n"
    "    float jitterX, jitterY, vx, vy;\n"
    "    float mvScaleX, mvScaleY, exposureScale, pad;\n"
    "};\n"
    "static float3 eval_scene(float2 uv, uint frame, uint flags, thread bool &moving, thread bool &reactive) {\n"
    "    float t = float(frame);\n"
    "    float2 bg = uv;\n"
    "    float stripe = sin((bg.x * 26.0f + bg.y * 14.0f) * 3.14159265f) > 0.0f ? 0.72f : 0.22f;\n"
    "    float checker = ((int(floor(bg.x * 16.0f)) + int(floor(bg.y * 9.0f))) & 1) ? 0.65f : 0.18f;\n"
    "    float3 col = float3(0.12f + 0.55f * bg.x, 0.14f + 0.45f * stripe, 0.16f + 0.50f * checker);\n"
    "    float2 center = float2(0.32f + 0.012f * t, 0.48f + 0.005f * t);\n"
    "    float d = length(uv - center);\n"
    "    moving = (d < 0.16f);\n"
    "    reactive = (d >= 0.14f && d < 0.16f);\n"
    "    if (moving) {\n"
    "        float ring = sin((uv.x - center.x) * 90.0f) > 0.0f ? 0.88f : 0.30f;\n"
    "        col = float3(0.85f, 0.28f + 0.45f * ring, 0.18f);\n"
    "    }\n"
    "    if ((flags & 1u) != 0u && d < 0.06f) {\n"
    "        col = float3(2.4f, 1.8f, 0.9f);\n"
    "    }\n"
    "    if ((flags & 4u) != 0u) {\n"
    "        col = float3(1.0f) - clamp(col, 0.0f, 1.0f);\n"
    "    }\n"
    "    return col;\n"
    "}\n"
    "kernel void gen_spatial(texture2d<float, access::write> outColor [[texture(0)]],\n"
    "                        constant FXSceneParams &p [[buffer(0)]],\n"
    "                        uint2 gid [[thread_position_in_grid]]) {\n"
    "    if (gid.x >= p.width || gid.y >= p.height) return;\n"
    "    float2 uv = (float2(gid) + 0.5f) / float2(float(p.width), float(p.height));\n"
    "    bool moving = false, reactive = false;\n"
    "    float3 col = eval_scene(uv, p.frame, p.flags, moving, reactive);\n"
    "    outColor.write(float4(col, 1.0f), gid);\n"
    "}\n"
    "kernel void gen_temporal(texture2d<float, access::write> outColor [[texture(0)]],\n"
    "                         texture2d<float, access::write> outDepth [[texture(1)]],\n"
    "                         texture2d<float, access::write> outMotion [[texture(2)]],\n"
    "                         texture2d<float, access::write> outReactive [[texture(3)]],\n"
    "                         constant FXSceneParams &p [[buffer(0)]],\n"
    "                         uint2 gid [[thread_position_in_grid]]) {\n"
    "    if (gid.x >= p.width || gid.y >= p.height) return;\n"
    "    float2 size = float2(float(p.width), float(p.height));\n"
    "    float2 uv = (float2(gid) + 0.5f + float2(p.jitterX, p.jitterY)) / size;\n"
    "    bool moving = false, reactive = false;\n"
    "    float3 col = eval_scene(uv, p.frame, p.flags, moving, reactive) * p.exposureScale;\n"
    "    bool rev = (p.flags & 2u) != 0u;\n"
    "    float depth = moving ? (rev ? 0.80f : 0.20f) : (rev ? 0.20f : 0.80f);\n"
    "    float2 mvPx = moving ? float2(-p.vx, -p.vy) : float2(0.0f, 0.0f);\n"
    "    float2 mv = mvPx / float2(p.mvScaleX, p.mvScaleY);\n"
    "    outColor.write(float4(col, 1.0f), gid);\n"
    "    outDepth.write(float4(depth, 0.0f, 0.0f, 1.0f), gid);\n"
    "    outMotion.write(float4(mv.x, mv.y, 0.0f, 0.0f), gid);\n"
    "    outReactive.write(float4(reactive ? 0.85f : 0.0f, 0.0f, 0.0f, 1.0f), gid);\n"
    "}\n"
    "kernel void gen_temporal_color_only(texture2d<float, access::write> outColor [[texture(0)]],\n"
    "                                    texture2d<float, access::write> outMotion [[texture(1)]],\n"
    "                                    constant FXSceneParams &p [[buffer(0)]],\n"
    "                                    uint2 gid [[thread_position_in_grid]]) {\n"
    "    if (gid.x >= p.width || gid.y >= p.height) return;\n"
    "    float2 size = float2(float(p.width), float(p.height));\n"
    "    float2 uv = (float2(gid) + 0.5f + float2(p.jitterX, p.jitterY)) / size;\n"
    "    bool moving = false, reactive = false;\n"
    "    float3 col = eval_scene(uv, p.frame, p.flags, moving, reactive) * p.exposureScale;\n"
    "    float2 mvPx = moving ? float2(-p.vx, -p.vy) : float2(0.0f, 0.0f);\n"
    "    float2 mv = mvPx / float2(p.mvScaleX, p.mvScaleY);\n"
    "    outColor.write(float4(col, 1.0f), gid);\n"
    "    outMotion.write(float4(mv.x, mv.y, 0.0f, 0.0f), gid);\n"
    "}\n"
    "kernel void write_exposure(texture2d<float, access::write> outExp [[texture(0)]],\n"
    "                           constant float &val [[buffer(0)]],\n"
    "                           uint2 gid [[thread_position_in_grid]]) {\n"
    "    if (gid.x == 0 && gid.y == 0) outExp.write(float4(val, 0.0f, 0.0f, 1.0f), gid);\n"
    "}\n";
}

static void dispatch_2d(id<MTLComputeCommandEncoder> enc, id<MTLComputePipelineState> pso, NSUInteger w, NSUInteger h) {
    [enc setComputePipelineState:pso];
    MTLSize tg = MTLSizeMake(16, 16, 1);
    MTLSize grid = MTLSizeMake((w + tg.width - 1) / tg.width, (h + tg.height - 1) / tg.height, 1);
    [enc dispatchThreadgroups:grid threadsPerThreadgroup:tg];
}

static int compare_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (da > db) - (da < db);
}

static void run_spatial_suite(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLComputePipelineState> genSpatial) {
    struct SpatialCase {
        const char *name;
        MTLPixelFormat fmt;
        MTLFXSpatialScalerColorProcessingMode mode;
        uint32_t hdrFlag;
    };
    const struct SpatialCase cases[] = {
        {"BGRA8_Perceptual", MTLPixelFormatBGRA8Unorm, MTLFXSpatialScalerColorProcessingModePerceptual, 0},
        {"BGRA8_Linear", MTLPixelFormatBGRA8Unorm, MTLFXSpatialScalerColorProcessingModeLinear, 0},
        {"RGBA16F_Linear", MTLPixelFormatRGBA16Float, MTLFXSpatialScalerColorProcessingModeLinear, 0},
        {"RGBA16F_HDR", MTLPixelFormatRGBA16Float, MTLFXSpatialScalerColorProcessingModeHDR, 1},
        {"RGB10A2_Perceptual", MTLPixelFormatRGB10A2Unorm, MTLFXSpatialScalerColorProcessingModePerceptual, 0},
        {"RGB10A2_Linear", MTLPixelFormatRGB10A2Unorm, MTLFXSpatialScalerColorProcessingModeLinear, 0},
    };
    const NSUInteger inW = 160, inH = 90, outW = 320, outH = 180;
    id<MTLFence> fence = [device newFence];
    require(fence != nil, "spatial newFence failed");

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        MTLFXSpatialScalerDescriptor *desc = [MTLFXSpatialScalerDescriptor new];
        desc.inputWidth = inW;
        desc.inputHeight = inH;
        desc.outputWidth = outW;
        desc.outputHeight = outH;
        desc.colorTextureFormat = cases[i].fmt;
        desc.outputTextureFormat = cases[i].fmt;
        desc.colorProcessingMode = cases[i].mode;
        id<MTLFXSpatialScaler> scaler = [desc newSpatialScalerWithDevice:device];
        require(scaler != nil, "newSpatialScalerWithDevice failed");

        id<MTLTexture> inTex = make_tex(device, cases[i].fmt, inW, inH, scaler.colorTextureUsage | MTLTextureUsageShaderWrite);
        id<MTLTexture> outTex = make_tex(device, cases[i].fmt, outW, outH, scaler.outputTextureUsage | MTLTextureUsageShaderRead);
        id<MTLTexture> gtTex = make_tex(device, cases[i].fmt, outW, outH, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);

        FXSceneParams pIn = {.width = (uint32_t)inW, .height = (uint32_t)inH, .frame = 0, .flags = cases[i].hdrFlag};
        FXSceneParams pGt = {.width = (uint32_t)outW, .height = (uint32_t)outH, .frame = 0, .flags = cases[i].hdrFlag};

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setTexture:inTex atIndex:0];
        [enc setBytes:&pIn length:sizeof(pIn) atIndex:0];
        dispatch_2d(enc, genSpatial, inW, inH);
        [enc setTexture:gtTex atIndex:0];
        [enc setBytes:&pGt length:sizeof(pGt) atIndex:0];
        dispatch_2d(enc, genSpatial, outW, outH);
        [enc updateFence:fence];
        [enc endEncoding];

        scaler.colorTexture = inTex;
        scaler.outputTexture = outTex;
        scaler.fence = fence;
        [scaler encodeToCommandBuffer:cb];
        finish_cb(cb, cases[i].name);

        float maxCh = 0.0f;
        size_t nonZero = 0;
        float *outRGB = readback_rgb(device, queue, outTex, &maxCh, &nonZero);
        float *gtRGB = readback_rgb(device, queue, gtTex, NULL, NULL);
        const double peak = cases[i].hdrFlag ? 2.4 : 1.0;
        const double psnr = interior_psnr(outRGB, gtRGB, outW, outH, peak);
        printf("SPATIAL_PASS case=%s nonzero=%zu max=%.3f psnr=%.2f dB\n", cases[i].name, nonZero, (double)maxCh, psnr);
        require(nonZero > (outW * outH) / 2, "spatial output unexpectedly dark");
        if (cases[i].hdrFlag) require(maxCh > 1.1f, "spatial HDR mode clamped specular peak");
        require(psnr >= 12.0, "spatial PSNR below floor");
        free(outRGB);
        free(gtRGB);
    }

    // Dynamic inputContentWidth / inputContentHeight test.
    MTLFXSpatialScalerDescriptor *dynDesc = [MTLFXSpatialScalerDescriptor new];
    dynDesc.inputWidth = 256;
    dynDesc.inputHeight = 144;
    dynDesc.outputWidth = 512;
    dynDesc.outputHeight = 288;
    dynDesc.colorTextureFormat = MTLPixelFormatRGBA16Float;
    dynDesc.outputTextureFormat = MTLPixelFormatRGBA16Float;
    dynDesc.colorProcessingMode = MTLFXSpatialScalerColorProcessingModeLinear;
    id<MTLFXSpatialScaler> dynScaler = [dynDesc newSpatialScalerWithDevice:device];
    require(dynScaler != nil, "dynamic spatial scaler creation failed");
    id<MTLTexture> dynIn = make_tex(device, MTLPixelFormatRGBA16Float, 256, 144, dynScaler.colorTextureUsage | MTLTextureUsageShaderWrite);
    id<MTLTexture> dynOut = make_tex(device, MTLPixelFormatRGBA16Float, 512, 288, dynScaler.outputTextureUsage | MTLTextureUsageShaderRead);
    const NSUInteger dynSizes[2][2] = {{256, 144}, {192, 108}};
    for (int s = 0; s < 2; ++s) {
        FXSceneParams p = {.width = (uint32_t)dynSizes[s][0], .height = (uint32_t)dynSizes[s][1], .frame = (uint32_t)s, .flags = 0};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setTexture:dynIn atIndex:0];
        [enc setBytes:&p length:sizeof(p) atIndex:0];
        dispatch_2d(enc, genSpatial, dynSizes[s][0], dynSizes[s][1]);
        [enc updateFence:fence];
        [enc endEncoding];
        dynScaler.colorTexture = dynIn;
        dynScaler.outputTexture = dynOut;
        dynScaler.inputContentWidth = dynSizes[s][0];
        dynScaler.inputContentHeight = dynSizes[s][1];
        dynScaler.fence = fence;
        [dynScaler encodeToCommandBuffer:cb];
        finish_cb(cb, "spatial dynamic content size");
        size_t nonZero = 0;
        float *outRGB = readback_rgb(device, queue, dynOut, NULL, &nonZero);
        require(nonZero > (512u * 288u) / 2u, "spatial dynamic content output dark");
        free(outRGB);
    }
    puts("SPATIAL_DYNAMIC_PASS sizes=256x144,192x108->512x288");
}

static void run_temporal_suite(id<MTLDevice> device, id<MTLCommandQueue> queue,
                               id<MTLComputePipelineState> genTemporal,
                               id<MTLComputePipelineState> genTemporalColorOnly,
                               id<MTLComputePipelineState> genSpatialGt,
                               id<MTLComputePipelineState> writeExposure) {
    const NSUInteger inW = 160, inH = 90, outW = 320, outH = 180;
    const float vx = 0.012f * (float)inW;
    const float vy = 0.005f * (float)inH;
    id<MTLFence> fence = [device newFence];
    require(fence != nil, "temporal newFence failed");

    // 1) 16-frame Halton(2,3) convergence + reactive mask + autoExposure + reversed R32Float depth + fence + scene-cut reset.
    MTLFXTemporalScalerDescriptor *desc = [MTLFXTemporalScalerDescriptor new];
    desc.inputWidth = inW;
    desc.inputHeight = inH;
    desc.outputWidth = outW;
    desc.outputHeight = outH;
    desc.colorTextureFormat = MTLPixelFormatRGBA16Float;
    desc.depthTextureFormat = MTLPixelFormatR32Float;
    desc.motionTextureFormat = MTLPixelFormatRG16Float;
    desc.outputTextureFormat = MTLPixelFormatRGBA16Float;
    desc.autoExposureEnabled = YES;
    if (@available(macOS 14.4, *)) {
        desc.reactiveMaskTextureEnabled = YES;
        desc.reactiveMaskTextureFormat = MTLPixelFormatR8Unorm;
    }
    id<MTLFXTemporalScaler> scaler = [desc newTemporalScalerWithDevice:device];
    require(scaler != nil, "newTemporalScalerWithDevice (convergence) failed");
    scaler.depthReversed = YES;
    scaler.motionVectorScaleX = 1.0f;
    scaler.motionVectorScaleY = 1.0f;

    MTLTextureUsage reactiveUsage = MTLTextureUsageShaderRead;
    if (@available(macOS 14.4, *)) reactiveUsage = scaler.reactiveTextureUsage;

    id<MTLTexture> colorTex = make_tex(device, MTLPixelFormatRGBA16Float, inW, inH, scaler.colorTextureUsage | MTLTextureUsageShaderWrite);
    id<MTLTexture> depthTex = make_tex(device, MTLPixelFormatR32Float, inW, inH, scaler.depthTextureUsage | MTLTextureUsageShaderWrite);
    id<MTLTexture> motionTex = make_tex(device, MTLPixelFormatRG16Float, inW, inH, scaler.motionTextureUsage | MTLTextureUsageShaderWrite);
    id<MTLTexture> reactiveTex = make_tex(device, MTLPixelFormatR8Unorm, inW, inH, reactiveUsage | MTLTextureUsageShaderWrite);
    id<MTLTexture> outTex = make_tex(device, MTLPixelFormatRGBA16Float, outW, outH, scaler.outputTextureUsage | MTLTextureUsageShaderRead);
    id<MTLTexture> gtTex = make_tex(device, MTLPixelFormatRGBA16Float, outW, outH, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);

    double psnr0 = 0.0, psnr15 = 0.0;
    for (uint32_t f = 0; f < 16; ++f) {
        const float jx = halton(f + 1u, 2u);
        const float jy = halton(f + 1u, 3u);
        FXSceneParams p = {
            .width = (uint32_t)inW, .height = (uint32_t)inH, .frame = f, .flags = 2u,
            .jitterX = jx, .jitterY = jy, .vx = vx, .vy = vy,
            .mvScaleX = 1.0f, .mvScaleY = 1.0f, .exposureScale = 1.0f,
        };
        FXSceneParams pGt = {.width = (uint32_t)outW, .height = (uint32_t)outH, .frame = f, .flags = 0u};

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setTexture:colorTex atIndex:0];
        [enc setTexture:depthTex atIndex:1];
        [enc setTexture:motionTex atIndex:2];
        [enc setTexture:reactiveTex atIndex:3];
        [enc setBytes:&p length:sizeof(p) atIndex:0];
        dispatch_2d(enc, genTemporal, inW, inH);
        [enc setTexture:gtTex atIndex:0];
        [enc setBytes:&pGt length:sizeof(pGt) atIndex:0];
        dispatch_2d(enc, genSpatialGt, outW, outH);
        [enc updateFence:fence];
        [enc endEncoding];

        scaler.colorTexture = colorTex;
        scaler.depthTexture = depthTex;
        scaler.motionTexture = motionTex;
        if (@available(macOS 14.4, *)) scaler.reactiveMaskTexture = reactiveTex;
        scaler.outputTexture = outTex;
        scaler.jitterOffsetX = jx;
        scaler.jitterOffsetY = jy;
        scaler.reset = (f == 0);
        scaler.fence = fence;
        [scaler encodeToCommandBuffer:cb];
        finish_cb(cb, "temporal convergence frame");

        if (f == 0 || f == 15) {
            float *outRGB = readback_rgb(device, queue, outTex, NULL, NULL);
            float *gtRGB = readback_rgb(device, queue, gtTex, NULL, NULL);
            double psnr = interior_psnr(outRGB, gtRGB, outW, outH, 1.0);
            if (f == 0) psnr0 = psnr;
            else psnr15 = psnr;
            free(outRGB);
            free(gtRGB);
        }
    }
    printf("TEMPORAL_CONVERGENCE_PASS frames=16 psnr_f0=%.2f dB psnr_f15=%.2f dB\n", psnr0, psnr15);
    require(psnr15 >= 14.0, "temporal frame 15 PSNR too low");
    require(psnr15 >= psnr0 - 1.5, "temporal frame 15 regressed materially vs frame 0");

    // Scene cut reset oracle: invert colors with reset=YES and verify output matches inverted GT, not prior scene.
    {
        FXSceneParams p = {
            .width = (uint32_t)inW, .height = (uint32_t)inH, .frame = 16, .flags = 2u | 4u,
            .jitterX = 0.0f, .jitterY = 0.0f, .vx = 0.0f, .vy = 0.0f,
            .mvScaleX = 1.0f, .mvScaleY = 1.0f, .exposureScale = 1.0f,
        };
        FXSceneParams pInvGt = {.width = (uint32_t)outW, .height = (uint32_t)outH, .frame = 16, .flags = 4u};
        FXSceneParams pOldGt = {.width = (uint32_t)outW, .height = (uint32_t)outH, .frame = 15, .flags = 0u};

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setTexture:colorTex atIndex:0];
        [enc setTexture:depthTex atIndex:1];
        [enc setTexture:motionTex atIndex:2];
        [enc setTexture:reactiveTex atIndex:3];
        [enc setBytes:&p length:sizeof(p) atIndex:0];
        dispatch_2d(enc, genTemporal, inW, inH);
        [enc updateFence:fence];
        [enc endEncoding];

        scaler.jitterOffsetX = 0.0f;
        scaler.jitterOffsetY = 0.0f;
        scaler.reset = YES;
        scaler.fence = fence;
        [scaler encodeToCommandBuffer:cb];
        finish_cb(cb, "temporal scene cut reset");

        float *outRGB = readback_rgb(device, queue, outTex, NULL, NULL);

        id<MTLCommandBuffer> gtCb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> gtEnc = [gtCb computeCommandEncoder];
        [gtEnc setTexture:gtTex atIndex:0];
        [gtEnc setBytes:&pInvGt length:sizeof(pInvGt) atIndex:0];
        dispatch_2d(gtEnc, genSpatialGt, outW, outH);
        [gtEnc endEncoding];
        finish_cb(gtCb, "gt inverted");
        float *invRGB = readback_rgb(device, queue, gtTex, NULL, NULL);

        gtCb = [queue commandBuffer];
        gtEnc = [gtCb computeCommandEncoder];
        [gtEnc setTexture:gtTex atIndex:0];
        [gtEnc setBytes:&pOldGt length:sizeof(pOldGt) atIndex:0];
        dispatch_2d(gtEnc, genSpatialGt, outW, outH);
        [gtEnc endEncoding];
        finish_cb(gtCb, "gt old");
        float *oldRGB = readback_rgb(device, queue, gtTex, NULL, NULL);

        double psnrNew = interior_psnr(outRGB, invRGB, outW, outH, 1.0);
        double psnrOld = interior_psnr(outRGB, oldRGB, outW, outH, 1.0);
        printf("TEMPORAL_RESET_PASS psnr_new=%.2f dB psnr_old=%.2f dB\n", psnrNew, psnrOld);
        require(psnrNew > psnrOld + 4.0, "temporal reset did not flush history on scene cut");
        free(outRGB);
        free(invRGB);
        free(oldRGB);
    }

    // 2) Normal depth (depthReversed = NO) with hardware Depth32Float attachment.
    {
        MTLFXTemporalScalerDescriptor *nd = [MTLFXTemporalScalerDescriptor new];
        nd.inputWidth = inW;
        nd.inputHeight = inH;
        nd.outputWidth = outW;
        nd.outputHeight = outH;
        nd.colorTextureFormat = MTLPixelFormatRGBA16Float;
        nd.depthTextureFormat = MTLPixelFormatDepth32Float;
        nd.motionTextureFormat = MTLPixelFormatRG16Float;
        nd.outputTextureFormat = MTLPixelFormatRGBA16Float;
        nd.autoExposureEnabled = YES;
        id<MTLFXTemporalScaler> nScaler = [nd newTemporalScalerWithDevice:device];
        require(nScaler != nil, "temporal Depth32Float scaler creation failed");
        nScaler.depthReversed = NO;
        nScaler.motionVectorScaleX = (float)inW;
        nScaler.motionVectorScaleY = (float)inH;

        id<MTLTexture> hwDepth = make_tex(device, MTLPixelFormatDepth32Float, inW, inH,
                                          nScaler.depthTextureUsage | MTLTextureUsageRenderTarget);
        for (uint32_t f = 0; f < 4; ++f) {
            FXSceneParams p = {
                .width = (uint32_t)inW, .height = (uint32_t)inH, .frame = f, .flags = 0u,
                .jitterX = halton(f + 1u, 2u), .jitterY = halton(f + 1u, 3u),
                .vx = vx, .vy = vy, .mvScaleX = (float)inW, .mvScaleY = (float)inH, .exposureScale = 1.0f,
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.depthAttachment.texture = hwDepth;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.clearDepth = 0.5;
            id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
            [renc endEncoding];

            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setTexture:colorTex atIndex:0];
            [enc setTexture:motionTex atIndex:1];
            [enc setBytes:&p length:sizeof(p) atIndex:0];
            dispatch_2d(enc, genTemporalColorOnly, inW, inH);
            [enc endEncoding];

            nScaler.colorTexture = colorTex;
            nScaler.depthTexture = hwDepth;
            nScaler.motionTexture = motionTex;
            nScaler.outputTexture = outTex;
            nScaler.jitterOffsetX = p.jitterX;
            nScaler.jitterOffsetY = p.jitterY;
            nScaler.reset = (f == 0);
            [nScaler encodeToCommandBuffer:cb];
            finish_cb(cb, "temporal Depth32Float + normalized motion");
        }
        size_t nonZero = 0;
        float *outRGB = readback_rgb(device, queue, outTex, NULL, &nonZero);
        require(nonZero > (outW * outH) / 2, "Depth32Float temporal output dark");
        free(outRGB);
        puts("TEMPORAL_DEPTH32F_NORMMV_PASS depthReversed=NO mvScale=WxH");
    }

    // 3) Manual exposure (1x1 R16Float exposureTexture + preExposure) + dynamic inputContentWidth/Height.
    {
        MTLFXTemporalScalerDescriptor *md = [MTLFXTemporalScalerDescriptor new];
        md.inputWidth = inW;
        md.inputHeight = inH;
        md.outputWidth = outW;
        md.outputHeight = outH;
        md.colorTextureFormat = MTLPixelFormatRGBA16Float;
        md.depthTextureFormat = MTLPixelFormatR32Float;
        md.motionTextureFormat = MTLPixelFormatRG16Float;
        md.outputTextureFormat = MTLPixelFormatRGBA16Float;
        md.autoExposureEnabled = NO;
        md.inputContentPropertiesEnabled = YES;
        float minSup = 1.0f, maxSup = 3.0f;
        if (@available(macOS 14.0, *)) {
            minSup = [MTLFXTemporalScalerDescriptor supportedInputContentMinScaleForDevice:device];
            maxSup = [MTLFXTemporalScalerDescriptor supportedInputContentMaxScaleForDevice:device];
        }
        const float fullScale = (float)outW / (float)inW;
        const float minScale = fmaxf(minSup, fminf(fullScale, maxSup));
        const float maxScale = fmaxf(minScale, fminf(3.0f, maxSup));
        md.inputContentMinScale = minScale;
        md.inputContentMaxScale = maxScale;

        id<MTLFXTemporalScaler> mScaler = [md newTemporalScalerWithDevice:device];
        require(mScaler != nil, "temporal manual exposure + dynamic scaler creation failed");
        mScaler.depthReversed = YES;
        mScaler.preExposure = 0.5f;
        id<MTLTexture> expTex = make_tex(device, MTLPixelFormatR16Float, 1, 1,
                                         MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

        const float expVal = 2.0f;
        id<MTLCommandBuffer> initCb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> initEnc = [initCb computeCommandEncoder];
        [initEnc setTexture:expTex atIndex:0];
        [initEnc setBytes:&expVal length:sizeof(expVal) atIndex:0];
        [initEnc setComputePipelineState:writeExposure];
        [initEnc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [initEnc endEncoding];
        finish_cb(initCb, "init exposure texture");

        const float midScale = fminf(maxScale, fmaxf(minScale, 2.5f));
        NSUInteger midW = (NSUInteger)ceilf((float)outW / midScale);
        NSUInteger midH = (NSUInteger)ceilf((float)outH / midScale);
        if (midW > inW) midW = inW;
        if (midH > inH) midH = inH;
        const NSUInteger stepW[3] = {inW, midW, inW};
        const NSUInteger stepH[3] = {inH, midH, inH};
        for (uint32_t f = 0; f < 3; ++f) {
            FXSceneParams p = {
                .width = (uint32_t)stepW[f], .height = (uint32_t)stepH[f], .frame = f, .flags = 2u,
                .jitterX = halton(f + 1u, 2u), .jitterY = halton(f + 1u, 3u),
                .vx = vx, .vy = vy, .mvScaleX = 1.0f, .mvScaleY = 1.0f, .exposureScale = 0.5f,
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setTexture:colorTex atIndex:0];
            [enc setTexture:depthTex atIndex:1];
            [enc setTexture:motionTex atIndex:2];
            [enc setTexture:reactiveTex atIndex:3];
            [enc setBytes:&p length:sizeof(p) atIndex:0];
            dispatch_2d(enc, genTemporal, stepW[f], stepH[f]);
            [enc endEncoding];

            mScaler.colorTexture = colorTex;
            mScaler.depthTexture = depthTex;
            mScaler.motionTexture = motionTex;
            mScaler.exposureTexture = expTex;
            mScaler.outputTexture = outTex;
            mScaler.inputContentWidth = stepW[f];
            mScaler.inputContentHeight = stepH[f];
            mScaler.jitterOffsetX = p.jitterX;
            mScaler.jitterOffsetY = p.jitterY;
            mScaler.reset = (f == 0);
            [mScaler encodeToCommandBuffer:cb];
            finish_cb(cb, "temporal manual exposure + dynamic");
        }
        size_t nonZero = 0;
        float *outRGB = readback_rgb(device, queue, outTex, NULL, &nonZero);
        require(nonZero > (outW * outH) / 2, "manual exposure temporal output dark");
        free(outRGB);
        printf("TEMPORAL_MANUAL_EXPOSURE_DYNAMIC_PASS scaleRange=[%.2f,%.2f]\n", (double)minScale, (double)maxScale);
    }
}

static void bench_preset(id<MTLDevice> device, id<MTLCommandQueue> queue,
                         id<MTLComputePipelineState> genSpatial,
                         id<MTLComputePipelineState> genTemporal,
                         BOOL temporal, const char *label,
                         NSUInteger inW, NSUInteger inH, NSUInteger outW, NSUInteger outH,
                         uint32_t iters) {
    id<MTLFXSpatialScaler> spatialScaler = nil;
    id<MTLFXTemporalScaler> temporalScaler = nil;
    id<MTLTexture> colorTex = nil, depthTex = nil, motionTex = nil, reactiveTex = nil, outTex = nil;
    if (!temporal) {
        MTLFXSpatialScalerDescriptor *d = [MTLFXSpatialScalerDescriptor new];
        d.inputWidth = inW;
        d.inputHeight = inH;
        d.outputWidth = outW;
        d.outputHeight = outH;
        d.colorTextureFormat = MTLPixelFormatRGBA16Float;
        d.outputTextureFormat = MTLPixelFormatRGBA16Float;
        d.colorProcessingMode = MTLFXSpatialScalerColorProcessingModeHDR;
        spatialScaler = [d newSpatialScalerWithDevice:device];
        require(spatialScaler != nil, "bench spatial scaler failed");
        colorTex = make_tex(device, MTLPixelFormatRGBA16Float, inW, inH, spatialScaler.colorTextureUsage | MTLTextureUsageShaderWrite);
        outTex = make_tex(device, MTLPixelFormatRGBA16Float, outW, outH, spatialScaler.outputTextureUsage | MTLTextureUsageShaderRead);
    } else {
        MTLFXTemporalScalerDescriptor *d = [MTLFXTemporalScalerDescriptor new];
        d.inputWidth = inW;
        d.inputHeight = inH;
        d.outputWidth = outW;
        d.outputHeight = outH;
        d.colorTextureFormat = MTLPixelFormatRGBA16Float;
        d.depthTextureFormat = MTLPixelFormatR32Float;
        d.motionTextureFormat = MTLPixelFormatRG16Float;
        d.outputTextureFormat = MTLPixelFormatRGBA16Float;
        d.autoExposureEnabled = YES;
        temporalScaler = [d newTemporalScalerWithDevice:device];
        require(temporalScaler != nil, "bench temporal scaler failed");
        temporalScaler.depthReversed = YES;
        colorTex = make_tex(device, MTLPixelFormatRGBA16Float, inW, inH, temporalScaler.colorTextureUsage | MTLTextureUsageShaderWrite);
        depthTex = make_tex(device, MTLPixelFormatR32Float, inW, inH, temporalScaler.depthTextureUsage | MTLTextureUsageShaderWrite);
        motionTex = make_tex(device, MTLPixelFormatRG16Float, inW, inH, temporalScaler.motionTextureUsage | MTLTextureUsageShaderWrite);
        reactiveTex = make_tex(device, MTLPixelFormatR8Unorm, inW, inH, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        outTex = make_tex(device, MTLPixelFormatRGBA16Float, outW, outH, temporalScaler.outputTextureUsage | MTLTextureUsageShaderRead);
    }

    // Seed inputs once so benchmark isolates scaler execution.
    {
        FXSceneParams p = {
            .width = (uint32_t)inW, .height = (uint32_t)inH, .frame = 0, .flags = temporal ? 2u : 1u,
            .vx = 1.0f, .vy = 0.5f, .mvScaleX = 1.0f, .mvScaleY = 1.0f, .exposureScale = 1.0f,
        };
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!temporal) {
            [enc setTexture:colorTex atIndex:0];
            [enc setBytes:&p length:sizeof(p) atIndex:0];
            dispatch_2d(enc, genSpatial, inW, inH);
        } else {
            [enc setTexture:colorTex atIndex:0];
            [enc setTexture:depthTex atIndex:1];
            [enc setTexture:motionTex atIndex:2];
            [enc setTexture:reactiveTex atIndex:3];
            [enc setBytes:&p length:sizeof(p) atIndex:0];
            dispatch_2d(enc, genTemporal, inW, inH);
        }
        [enc endEncoding];
        finish_cb(cb, "bench seed inputs");
    }

    const uint32_t warmup = 4;
    double *wallMs = calloc(iters, sizeof(double));
    require(wallMs != NULL, "calloc wallMs failed");
    double sumWall = 0.0, sumGpu = 0.0;
    uint32_t gpuSamples = 0;
    for (uint32_t i = 0; i < warmup + iters; ++i) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (!temporal) {
            spatialScaler.colorTexture = colorTex;
            spatialScaler.outputTexture = outTex;
            [spatialScaler encodeToCommandBuffer:cb];
        } else {
            temporalScaler.colorTexture = colorTex;
            temporalScaler.depthTexture = depthTex;
            temporalScaler.motionTexture = motionTex;
            temporalScaler.outputTexture = outTex;
            temporalScaler.jitterOffsetX = halton(i + 1u, 2u);
            temporalScaler.jitterOffsetY = halton(i + 1u, 3u);
            temporalScaler.reset = (i == 0);
            [temporalScaler encodeToCommandBuffer:cb];
        }
        const CFTimeInterval t0 = CACurrentMediaTime();
        finish_cb(cb, label);
        const CFTimeInterval t1 = CACurrentMediaTime();
        if (i >= warmup) {
            double ms = (t1 - t0) * 1000.0;
            wallMs[i - warmup] = ms;
            sumWall += ms;
            if (cb.GPUEndTime > cb.GPUStartTime) {
                sumGpu += (cb.GPUEndTime - cb.GPUStartTime) * 1000.0;
                ++gpuSamples;
            }
        }
    }
    qsort(wallMs, iters, sizeof(double), compare_double);
    const double p50 = wallMs[iters / 2];
    const double avg = sumWall / (double)iters;
    const double gpuAvg = gpuSamples ? (sumGpu / (double)gpuSamples) : 0.0;
    printf("BENCH label=%s in=%lux%lu out=%lux%lu iters=%u avg_ms=%.3f p50_ms=%.3f gpu_ms=%.3f fps=%.1f\n",
           label, (unsigned long)inW, (unsigned long)inH, (unsigned long)outW, (unsigned long)outH,
           iters, avg, p50, gpuAvg, avg > 0.0 ? (1000.0 / avg) : 0.0);
    free(wallMs);
}

// Compare the scheme-less URL used by the spatial scaler with the same file URL.
// Stop before MetalFX can install a missing function on the pipeline descriptor.
static int probe_spatial_library(id<MTLDevice> device) {
    NSBundle *framework = [NSBundle bundleForClass:MTLFXSpatialScalerDescriptor.class];
    NSURL *file = [framework URLForResource:@"default" withExtension:@"metallib"];
    require(file.isFileURL, "MetalFX default.metallib unavailable");
    NSURL *path = [NSURL URLWithString:file.path];
    require(path && !path.scheme && [path.path isEqualToString:file.path], "invalid spatial library path");
    for (NSURL *url in @[file, path]) {
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithURL:url error:&error];
        const char *scheme = url.scheme.UTF8String ?: "none";
        if (!library) {
            fprintf(stderr, "METALFX_NATIVE_FAIL: newLibraryWithURL scheme=%s path=%s error=%s/%ld %s\n",
                    scheme, url.path.UTF8String, error.domain.UTF8String ?: "unknown", (long)error.code,
                    error.localizedDescription.UTF8String ?: "no error returned");
            return 1;
        }
        for (NSString *name in @[@"MFX_Scale", @"MFX_Sharpen"]) {
            id<MTLFunction> function = [library newFunctionWithName:name];
            if (!function || function.functionType != MTLFunctionTypeKernel) {
                fprintf(stderr, "METALFX_NATIVE_FAIL: missing kernel %s scheme=%s\n", name.UTF8String, scheme);
                return 1;
            }
            printf("SPATIAL_LIBRARY scheme=%s kernel=%s\n", scheme, name.UTF8String);
        }
    }
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        const char *bundlePath = NULL;
        const char *backend = "apple";
        BOOL reference = NO;
        BOOL skipBench = NO;
        BOOL probeLibrary = NO;
        uint32_t iters = 20;

        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--bundle") && i + 1 < argc) {
                bundlePath = argv[++i];
            } else if (!strcmp(argv[i], "--backend") && i + 1 < argc) {
                backend = argv[++i];
            } else if (!strcmp(argv[i], "--iters") && i + 1 < argc) {
                unsigned long v = strtoul(argv[++i], NULL, 10);
                require(v >= 1 && v <= 500, "--iters out of range");
                iters = (uint32_t)v;
            } else if (!strcmp(argv[i], "--reference")) {
                reference = YES;
            } else if (!strcmp(argv[i], "--probe-spatial-library")) {
                probeLibrary = YES;
            } else if (!strcmp(argv[i], "--skip-bench")) {
                skipBench = YES;
            } else {
                fprintf(stderr, "Usage: %s [--bundle PATH] [--backend apple|fsr3] [--iters N] [--skip-bench] [--reference] [--probe-spatial-library]\n", argv[0]);
                return 2;
            }
        }

        if (!reference) {
            setenv("GARNET_METALFX_BACKEND", backend, 1);
            if (!strcmp(backend, "apple")) unsetenv("GARNET_METALFX_FRAMEGEN");
        }

        id<MTLDevice> device = nil;
        if (bundlePath) {
            setenv("RDNA4M_ALLOW", "1", 1);
            NSError *err = nil;
            if (![[NSBundle bundleWithPath:@(bundlePath)] loadAndReturnError:&err]) {
                fprintf(stderr, "METALFX_NATIVE_FAIL: bundle load: %s\n", err.localizedDescription.UTF8String);
                return 1;
            }
            Class cls = objc_getClass("GarnetDevice");
            require(cls != Nil, "GarnetDevice class missing");
            device = create_garnet_device(cls);
        } else {
            device = MTLCreateSystemDefaultDevice();
        }
        require(device != nil, "MTLDevice unavailable");
        printf("DEVICE name=%s backend=%s\n", device.name.UTF8String, backend);
        if (probeLibrary) return probe_spatial_library(device);

        if (!reference) {
            for (NSInteger family = 1001; family <= 1010; ++family)
                require(![device supportsFamily:(MTLGPUFamily)family], "Apple1..10 family must stay NO");
            if (@available(macOS 26.0, *)) {
                if (strcmp(backend, "apple") != 0) {
                    require([MTLFXTemporalDenoisedScalerDescriptor supportsDevice:device],
                            "MTLFXTemporalDenoisedScaler must be supported on Garnet FX backend");
                    MTLFXTemporalDenoisedScalerDescriptor *dd = [MTLFXTemporalDenoisedScalerDescriptor new];
                    dd.inputWidth = 128;
                    dd.inputHeight = 128;
                    dd.outputWidth = 256;
                    dd.outputHeight = 256;
                    dd.colorTextureFormat = MTLPixelFormatRGBA16Float;
                    dd.depthTextureFormat = MTLPixelFormatR32Float;
                    dd.motionTextureFormat = MTLPixelFormatRG16Float;
                    dd.outputTextureFormat = MTLPixelFormatRGBA16Float;
                    dd.normalTextureFormat = MTLPixelFormatRGBA16Float;
                    dd.denoiseStrengthMaskTextureEnabled = YES;
                    dd.denoiseStrengthMaskTextureFormat = MTLPixelFormatR8Unorm;
                    id<MTLFXTemporalDenoisedScaler> ds = [dd newTemporalDenoisedScalerWithDevice:device];
                    require(ds != nil, "MTLFXTemporalDenoisedScaler creation failed");
                    dd.outputTextureFormat = MTLPixelFormatR8Uint;
                    require([dd newTemporalDenoisedScalerWithDevice:device] == nil,
                            "MTLFXTemporalDenoisedScaler must reject invalid output format");
                }
            }
        }
        /* A diagnostic GPU family override can pass Apple's device check even
         * when its spatial scaler would install a nil compute function. */
        if (!reference && [device respondsToSelector:@selector(deviceInfoDictionary)]) {
            NSDictionary *info = [(id)device deviceInfoDictionary];
            NSNumber *ready = info[@"capabilities"][@"fx_ready"];
            require(!ready || ready.boolValue, "native MetalFX scaler unavailable (fx_ready=false)");
        }
        require([MTLFXSpatialScalerDescriptor supportsDevice:device], "MTLFXSpatialScaler unsupported");
        require([MTLFXTemporalScalerDescriptor supportsDevice:device], "MTLFXTemporalScaler unsupported");

        id<MTLCommandQueue> queue = [device newCommandQueue];
        require(queue != nil, "newCommandQueue failed");

        NSError *libErr = nil;
        MTLCompileOptions *opts = [MTLCompileOptions new];
        id<MTLLibrary> lib = [device newLibraryWithSource:scene_msl_source() options:opts error:&libErr];
        if (!lib) {
            fprintf(stderr, "METALFX_NATIVE_FAIL: MSL compile: %s\n", libErr.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLComputePipelineState> genSpatial = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"gen_spatial"] error:&libErr];
        id<MTLComputePipelineState> genTemporal = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"gen_temporal"] error:&libErr];
        id<MTLComputePipelineState> genTemporalColorOnly = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"gen_temporal_color_only"] error:&libErr];
        id<MTLComputePipelineState> writeExposure = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"write_exposure"] error:&libErr];
        require(genSpatial && genTemporal && genTemporalColorOnly && writeExposure, "compute pipeline build failed");

        run_spatial_suite(device, queue, genSpatial);
        run_temporal_suite(device, queue, genTemporal, genTemporalColorOnly, genSpatial, writeExposure);

        if (!skipBench) {
            bench_preset(device, queue, genSpatial, genTemporal, NO, "spatial_720p_1440p", 1280, 720, 2560, 1440, iters);
            bench_preset(device, queue, genSpatial, genTemporal, NO, "spatial_1080p_4k", 1920, 1080, 3840, 2160, iters);
            bench_preset(device, queue, genSpatial, genTemporal, YES, "temporal_720p_1440p", 1280, 720, 2560, 1440, iters);
            bench_preset(device, queue, genSpatial, genTemporal, YES, "temporal_1080p_4k", 1920, 1080, 3840, 2160, iters);
        }

        puts("METALFX_NATIVE_ALL_PASS");
        return 0;
    }
}
