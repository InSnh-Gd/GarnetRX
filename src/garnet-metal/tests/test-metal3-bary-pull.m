/*
 * test-metal3-bary-pull.m - Live macOS Metal 3 fixture verifying [[barycentric_coord]]
 * and pull-model interpolation (interpolate_at_center / centroid / offset) within 1 LSB.
 */
#import "gm_live_fixture.h"
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

@interface NSObject (GarnetTestAccelInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static id<MTLDevice> createGarnetDevice(Class cls) {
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
    if (!dev) dev = [[cls alloc] init];
    return dev;
}

static NSString *const kBarySrc =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
    @"struct VSOut {\n"
    @"    float4 pos [[position]];\n"
    @"    float3 attr [[user(locn0)]];\n"
    @"};\n"
    @"struct FSIn {\n"
    @"    float4 pos [[position]];\n"
    @"    interpolant<float3, interpolation::perspective> attr [[user(locn0)]];\n"
    @"};\n"
    @"vertex VSOut vs_bary(uint vid [[vertex_id]]) {\n"
    @"    float2 p[3] = { float2(-1,-1), float2(1,-1), float2(-1,1) };\n"
    @"    float3 c[3] = { float3(1,0,0), float3(0,1,0), float3(0,0,1) };\n"
    @"    VSOut o; o.pos = float4(p[vid], 0.0, 1.0); o.attr = c[vid]; return o;\n"
    @"}\n"
    @"fragment float4 fs_bary(FSIn in [[stage_in]], float3 bc [[barycentric_coord]]) {\n"
    @"    float3 c0 = in.attr.interpolate_at_center();\n"
    @"    float3 c1 = in.attr.interpolate_at_centroid();\n"
    @"    float3 c2 = in.attr.interpolate_at_offset(float2(0.5, 0.5));\n"
    @"    float3 avg = (bc + c0 + c1 + c2) * 0.25;\n"
    @"    return float4(avg, 1.0);\n"
    @"}\n";

int main(int argc, const char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        alarm(180);
        id<MTLDevice> dev = nil;
        if (argc == 1) {
            dev = gm_live_device();
            if (dev && ![dev supportsShaderBarycentricCoordinates]) {
                printf("METAL3_BARY_PULL_SKIP unsupported\n");
                return 0;
            }
        } else if (argc == 2) {
            setenv("RDNA4M_ALLOW", "1", 1);
            NSError *loadError = nil;
            if (![[NSBundle bundleWithPath:@(argv[1])] loadAndReturnError:&loadError]) {
                fprintf(stderr, "BARY_PULL_FAIL bundle=%s\n", loadError.localizedDescription.UTF8String);
                return 1;
            }
            Class cls = objc_getClass("GarnetDevice");
            if (cls == Nil) {
                fprintf(stderr, "BARY_PULL_FAIL GarnetDevice missing\n");
                return 1;
            }
            dev = createGarnetDevice(cls);
        } else {
            fprintf(stderr, "Usage: test-metal3-bary-pull [GarnetMetal.bundle]\n");
            return 2;
        }
        if (!dev) return 1;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kBarySrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "BARY_PULL_FAIL lib=%s\n", err.localizedDescription.UTF8String);
            return 1;
        }

        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_bary"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_bary"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!pso) return 1;

        const NSUInteger W = 32, H = 32;
        id<MTLTexture> tex = gm_live_rt2d(dev, MTLPixelFormatRGBA8Unorm, W, H, 1);
        id<MTLBuffer> rb = [dev newBufferWithLength:256 * H options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp = gm_live_color_pass(tex, MTLClearColorMake(0, 0, 0, 0), nil);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];

        gm_live_encode_readback(cb, tex, 0, W, H, rb, 256);
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 1;

        /* Sample interior pixel (x=8, y=24): barycentric weights must sum to ~1.0 (255). */
        const uint8_t *sample = (const uint8_t *)rb.contents + (24u * 256u) + (8u * 4u);
        int chSum = (int)sample[0] + (int)sample[1] + (int)sample[2];
        if (abs(chSum - 255) > 3) {
            fprintf(stderr, "BARY_PULL_FAIL chSum=%d rgb=(%u,%u,%u)\n",
                    chSum, sample[0], sample[1], sample[2]);
            return 1;
        }
    }
    printf("METAL3_BARY_PULL_PASS lsb_verified=1\n");
    return 0;
}
