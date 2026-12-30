// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Standalone Metal self-check binary (mtlprobe-direct) verifying GarnetMetal
// end-to-end across compute, offscreen quad, IOSurface sysdraw, and LUT paths.

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t monotonic_ms(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) {
        mach_timebase_info(&tb);
    }
    const uint64_t t = mach_absolute_time();
    return (t * tb.numer) / (tb.denom * 1000000ull);
}

/* GARNET_METAL_BUNDLE names the GarnetMetal binary to check without installing it. Without it the driver
 * that macOS itself loaded is checked. Never falls back to another driver or GPU: that would report PASS
 * for something else. */
static id<MTLDevice> acquire_garnet_device(void) {
    const char *path = getenv("GARNET_METAL_BUNDLE");
    if (!path || path[0] == '\0') {
        for (id<MTLDevice> dev in MTLCopyAllDevices()) {
            Class cls = NSClassFromString(@"GarnetDevice");
            if (cls && [(id)dev isKindOfClass:cls]) return dev;
        }
        fprintf(stderr, "mtlprobe-direct: macOS lists no Garnet device\n");
        return nil;
    }
    if (!dlopen(path, RTLD_NOW | RTLD_LOCAL)) {
        fprintf(stderr, "mtlprobe-direct: dlopen %s: %s\n", path, dlerror());
        return nil;
    }
    Class cls = NSClassFromString(@"GarnetDevice");
    Dl_info where;
    if (!cls || !dladdr((__bridge const void *)cls, &where) || strcmp(where.dli_fname, path) != 0) {
        fprintf(stderr, "mtlprobe-direct: GarnetDevice does not come from %s\n", path);
        return nil;
    }
    const io_service_t port =
        IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetAccelerator"));
    if (!port) {
        fprintf(stderr, "mtlprobe-direct: GarnetAccelerator service not found\n");
        return nil;
    }
    /* As the Metal framework does: principal class + accelerator port. */
    id raw = ((id (*)(Class, SEL))objc_msgSend)(cls, sel_registerName("alloc"));
    return ((id<MTLDevice> (*)(id, SEL, uint32_t))objc_msgSend)(
        raw, sel_registerName("initWithAcceleratorPort:"), port);
}

static id<MTLLibrary> compile_msl(id<MTLDevice> device, NSString *source) {
    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
    if (!lib && err) {
        fprintf(stderr, "mtlprobe-direct: MSL compile error: %s\n",
                err.localizedDescription.UTF8String);
    }
    return lib;
}

static BOOL check_compute(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    static NSString *const kSrc =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"kernel void sc_compute(device uint *dst [[buffer(0)]],\n"
        @"                       uint tid [[thread_position_in_grid]]) {\n"
        @"    dst[tid] = (tid * 3u) + 7u;\n"
        @"}\n";

    id<MTLLibrary> lib = compile_msl(device, kSrc);
    if (!lib) return NO;
    id<MTLFunction> fn = [lib newFunctionWithName:@"sc_compute"];
    if (!fn) return NO;

    NSError *err = nil;
    id<MTLComputePipelineState> pso = [device newComputePipelineStateWithFunction:fn error:&err];
    if (!pso) return NO;

    const uint32_t count = 256u;
    id<MTLBuffer> buf = [device newBufferWithLength:count * sizeof(uint32_t)
                                            options:MTLResourceStorageModeShared];
    if (!buf) return NO;
    memset(buf.contents, 0, count * sizeof(uint32_t));

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:buf offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(count, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return NO;

    const uint32_t *out = (const uint32_t *)buf.contents;
    for (uint32_t i = 0; i < count; ++i) {
        if (out[i] != (i * 3u) + 7u) return NO;
    }
    return YES;
}

static BOOL pixel_near(uint8_t got, uint8_t want) {
    int diff = (int)got - (int)want;
    return diff >= -3 && diff <= 3;
}

static BOOL check_quad(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    static NSString *const kSrc =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"vertex float4 sc_quad_vs(uint vid [[vertex_id]]) {\n"
        @"    float2 pos[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
        @"    return float4(pos[vid], 0.0, 1.0);\n"
        @"}\n"
        @"fragment float4 sc_quad_fs() {\n"
        @"    return float4(0.25, 0.50, 0.75, 1.0);\n"
        @"}\n";

    id<MTLLibrary> lib = compile_msl(device, kSrc);
    if (!lib) return NO;
    id<MTLFunction> vs = [lib newFunctionWithName:@"sc_quad_vs"];
    id<MTLFunction> fs = [lib newFunctionWithName:@"sc_quad_fs"];
    if (!vs || !fs) return NO;

    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = vs;
    rpd.fragmentFunction = fs;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;

    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) return NO;

    const NSUInteger dim = 64;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:dim
                                                                                 height:dim
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeManaged;
    id<MTLTexture> tex = [device newTextureWithDescriptor:td];
    if (!tex) return NO;

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = tex;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit synchronizeResource:tex];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return NO;

    uint8_t px[4] = {0, 0, 0, 0};
    [tex getBytes:px bytesPerRow:dim * 4 fromRegion:MTLRegionMake2D(dim / 2, dim / 2, 1, 1) mipmapLevel:0];
    // BGRA8Unorm: B=0.75 (~191), G=0.50 (~128), R=0.25 (~64), A=1.0 (255)
    return pixel_near(px[0], 191) && pixel_near(px[1], 128) &&
           pixel_near(px[2], 64) && pixel_near(px[3], 255);
}

static BOOL check_sysdraw(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    static NSString *const kSrc =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"vertex float4 sc_sys_vs(uint vid [[vertex_id]]) {\n"
        @"    float2 pos[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
        @"    return float4(pos[vid], 0.0, 1.0);\n"
        @"}\n"
        @"fragment float4 sc_sys_fs() {\n"
        @"    return float4(0.80, 0.20, 0.40, 1.0);\n"
        @"}\n";

    id<MTLLibrary> lib = compile_msl(device, kSrc);
    if (!lib) return NO;
    id<MTLFunction> vs = [lib newFunctionWithName:@"sc_sys_vs"];
    id<MTLFunction> fs = [lib newFunctionWithName:@"sc_sys_fs"];
    if (!vs || !fs) return NO;

    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = vs;
    rpd.fragmentFunction = fs;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) return NO;

    const uint32_t dim = 64u;
    const uint32_t bpr = dim * 4u;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(dim),
        (id)kIOSurfaceHeight: @(dim),
        (id)kIOSurfaceBytesPerElement: @(4),
        (id)kIOSurfaceBytesPerRow: @(bpr),
        (id)kIOSurfacePixelFormat: @(0x42475241u), // 'BGRA'
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surf) return NO;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:dim
                                                                                 height:dim
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [device newTextureWithDescriptor:td iosurface:surf plane:0];
    if (!tex) {
        CFRelease(surf);
        return NO;
    }

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = tex;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    BOOL ok = NO;
    if (cb.status == MTLCommandBufferStatusCompleted &&
        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
        const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
        const size_t stride = IOSurfaceGetBytesPerRow(surf);
        const uint8_t *px = base + (dim / 2) * stride + (dim / 2) * 4u;
        // BGRA8Unorm: B=0.40 (~102), G=0.20 (~51), R=0.80 (~204), A=1.0 (255)
        ok = pixel_near(px[0], 102) && pixel_near(px[1], 51) &&
             pixel_near(px[2], 204) && pixel_near(px[3], 255);
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    }
    CFRelease(surf);
    return ok;
}

static BOOL check_windowserver_lut(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    static NSString *const kSrc =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"struct VOut { float4 pos [[position]]; float2 uv; };\n"
        @"vertex VOut sc_lut_vs(uint vid [[vertex_id]]) {\n"
        @"    float2 pos[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
        @"    VOut o;\n"
        @"    o.pos = float4(pos[vid], 0.0, 1.0);\n"
        @"    o.uv = float2(0.5, 0.5);\n"
        @"    return o;\n"
        @"}\n"
        @"fragment float4 sc_lut_fs(VOut in [[stage_in]],\n"
        @"                          texture2d<float> src [[texture(0)]],\n"
        @"                          texture1d<float> lut [[texture(1)]]) {\n"
        @"    constexpr sampler s(coord::normalized, filter::nearest);\n"
        @"    float4 c = src.sample(s, in.uv);\n"
        @"    float r = lut.sample(s, c.r).r;\n"
        @"    float g = lut.sample(s, c.g).g;\n"
        @"    float b = lut.sample(s, c.b).b;\n"
        @"    return float4(r, g, b, c.a);\n"
        @"}\n";

    id<MTLLibrary> lib = compile_msl(device, kSrc);
    if (!lib) return NO;
    id<MTLFunction> vs = [lib newFunctionWithName:@"sc_lut_vs"];
    id<MTLFunction> fs = [lib newFunctionWithName:@"sc_lut_fs"];
    if (!vs || !fs) return NO;

    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = vs;
    rpd.fragmentFunction = fs;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!pso) return NO;

    enum { dim = 32 };
    MTLTextureDescriptor *srcTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:dim
                                                                                    height:dim
                                                                                 mipmapped:NO];
    srcTd.storageMode = MTLStorageModeManaged;
    srcTd.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> srcTex = [device newTextureWithDescriptor:srcTd];

    MTLTextureDescriptor *lutTd = [MTLTextureDescriptor new];
    lutTd.textureType = MTLTextureType1D;
    lutTd.pixelFormat = MTLPixelFormatRGBA8Unorm;
    lutTd.width = 256;
    lutTd.storageMode = MTLStorageModeManaged;
    lutTd.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> lutTex = [device newTextureWithDescriptor:lutTd];

    MTLTextureDescriptor *dstTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:dim
                                                                                    height:dim
                                                                                 mipmapped:NO];
    dstTd.storageMode = MTLStorageModeManaged;
    dstTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> dstTex = [device newTextureWithDescriptor:dstTd];
    if (!srcTex || !lutTex || !dstTex) return NO;

    // Input image: BGRA = (64, 128, 192, 255) -> RGBA = (192, 128, 64, 255).
    uint8_t srcBuf[dim * dim * 4];
    for (NSUInteger i = 0; i < dim * dim; ++i) {
        srcBuf[i * 4 + 0] = 64;
        srcBuf[i * 4 + 1] = 128;
        srcBuf[i * 4 + 2] = 192;
        srcBuf[i * 4 + 3] = 255;
    }
    [srcTex replaceRegion:MTLRegionMake2D(0, 0, dim, dim) mipmapLevel:0 withBytes:srcBuf bytesPerRow:dim * 4];

    // Inverted LUT: lut[i] = 255 - i.
    uint8_t lutBuf[256 * 4];
    for (uint32_t i = 0; i < 256u; ++i) {
        const uint8_t v = (uint8_t)(255u - i);
        lutBuf[i * 4 + 0] = v;
        lutBuf[i * 4 + 1] = v;
        lutBuf[i * 4 + 2] = v;
        lutBuf[i * 4 + 3] = 255u;
    }
    [lutTex replaceRegion:MTLRegionMake1D(0, 256) mipmapLevel:0 withBytes:lutBuf bytesPerRow:0];

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = dstTex;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pso];
    [enc setFragmentTexture:srcTex atIndex:0];
    [enc setFragmentTexture:lutTex atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];

    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit synchronizeResource:dstTex];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return NO;

    uint8_t px[4] = {0, 0, 0, 0};
    [dstTex getBytes:px bytesPerRow:dim * 4 fromRegion:MTLRegionMake2D(dim / 2, dim / 2, 1, 1) mipmapLevel:0];
    // Inverted BGRA: B=255-64=191, G=255-128=127, R=255-192=63, A=255
    return pixel_near(px[0], 191) && pixel_near(px[1], 127) &&
           pixel_near(px[2], 63) && pixel_near(px[3], 255);
}

typedef struct {
    const char *name;
    BOOL (*fn)(id<MTLDevice>, id<MTLCommandQueue>);
} SelfCheckCase;

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        const char *mode = (argc >= 2) ? argv[1] : "selfcheck";
        id<MTLDevice> device = acquire_garnet_device();
        if (!device) {
            fprintf(stderr, "mtlprobe-direct: no Metal device available\n");
            return 1;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!queue) {
            fprintf(stderr, "mtlprobe-direct: failed to create command queue\n");
            return 1;
        }

        const SelfCheckCase cases[] = {
            {"compute", check_compute},
            {"quad", check_quad},
            {"sysdraw", check_sysdraw},
            {"windowserver-lut", check_windowserver_lut},
        };
        const size_t caseCount = sizeof(cases) / sizeof(cases[0]);

        const BOOL runAll = (strcmp(mode, "selfcheck") == 0);
        uint64_t totalMs = 0;
        BOOL allOk = YES;
        BOOL matched = NO;

        for (size_t i = 0; i < caseCount; ++i) {
            if (!runAll && strcmp(mode, cases[i].name) != 0) continue;
            matched = YES;
            const uint64_t t0 = monotonic_ms();
            const BOOL ok = cases[i].fn(device, queue);
            const uint64_t dt = monotonic_ms() - t0;
            totalMs += dt;
            printf("%s %s %llu\n", ok ? "PASS" : "FAIL", cases[i].name, (unsigned long long)dt);
            if (!ok) allOk = NO;
        }

        if (!matched) {
            fprintf(stderr, "usage: mtlprobe-direct [selfcheck|compute|quad|sysdraw|windowserver-lut]\n");
            return 2;
        }
        if (runAll) {
            printf("TOTAL %llu\n", (unsigned long long)totalMs);
        }
        return allOk ? 0 : 1;
    }
}
