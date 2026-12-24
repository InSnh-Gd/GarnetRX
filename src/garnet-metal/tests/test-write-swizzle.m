// SPDX-License-Identifier: MIT
/* Textures that shaders write through their swizzle, as OpenCL channel orders need. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAIL(...) do { fprintf(stderr, "WRITE_SWIZZLE_FAIL " __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void put(texture2d<float, access::write> t [[texture(0)]], uint2 p [[thread_position_in_grid]]) {\n"
     "  t.write(float4(16.0f, 32.0f, 48.0f, 64.0f) / 255.0f, p); }\n"
     "kernel void get(texture2d<float> t [[texture(0)]], device uchar4 *o [[buffer(0)]],\n"
     "    uint2 p [[thread_position_in_grid]]) { o[p.y * 4 + p.x] = uchar4(round(t.read(p) * 255.0f)); }\n";

static MTLTextureDescriptor *descriptor(MTLTextureSwizzleChannels s, BOOL writeSwizzled) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    td.storageMode = MTLStorageModeShared;
    td.swizzle = s;
    SEL sel = NSSelectorFromString(@"setWriteSwizzleEnabled:");
    if (![td respondsToSelector:sel]) FAIL("the descriptor has no writeSwizzleEnabled");
    ((void (*)(id, SEL, BOOL))objc_msgSend)(td, sel, writeSwizzled);
    return td;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-write-swizzle BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        if (!lib) FAIL("%s", error.description.UTF8String);
        id<MTLComputePipelineState> pso[2] = {
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"put"] error:&error],
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"get"] error:&error]};
        if (!pso[0] || !pso[1]) FAIL("%s", error.description.UTF8String);
        id<MTLCommandQueue> q = [dev newCommandQueue];

        enum { R = MTLTextureSwizzleRed, G = MTLTextureSwizzleGreen, B = MTLTextureSwizzleBlue,
               A = MTLTextureSwizzleAlpha, O = MTLTextureSwizzleOne };
        /* The swizzle, the stored bytes after writing 16 32 48 64, and what reading gives back. */
        const struct { uint8_t s[4], stored[4], read[4]; } cases[] = {
            {{R, G, B, A}, {16, 32, 48, 64}, {16, 32, 48, 64}},
            {{B, G, R, A}, {48, 32, 16, 64}, {16, 32, 48, 64}},
            {{G, B, A, R}, {64, 16, 32, 48}, {16, 32, 48, 64}}, /* CL_ARGB: not its own inverse */
            {{A, R, G, B}, {32, 48, 64, 16}, {16, 32, 48, 64}},
        };
        for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
            const uint8_t *s = cases[c].s;
            id<MTLTexture> t = [dev newTextureWithDescriptor:
                descriptor(MTLTextureSwizzleChannelsMake(s[0], s[1], s[2], s[3]), YES)];
            if (!t) FAIL("case %zu: no texture", c);
            id<MTLBuffer> out = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            for (int i = 0; i < 2; ++i) {
                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                [e setComputePipelineState:pso[i]];
                [e setTexture:t atIndex:0];
                if (i) [e setBuffer:out offset:0 atIndex:0];
                [e dispatchThreads:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
                [e endEncoding];
            }
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.error) FAIL("%s", cb.error.description.UTF8String);
            uint8_t raw[64];
            [t getBytes:raw bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
            const uint8_t *got = out.contents;
            for (int i = 0; i < 64; i += 4)
                if (memcmp(raw + i, cases[c].stored, 4) || memcmp(got + i, cases[c].read, 4))
                    FAIL("case %zu: stored %d %d %d %d, read %d %d %d %d", c, raw[i], raw[i + 1], raw[i + 2],
                         raw[i + 3], got[i], got[i + 1], got[i + 2], got[i + 3]);
        }
        if ([dev newTextureWithDescriptor:descriptor(MTLTextureSwizzleChannelsMake(B, G, R, O), NO)])
            FAIL("a swizzled texture for writing was created without asking for swizzled writes");
        if (!((BOOL (*)(id, SEL))objc_msgSend)(dev, NSSelectorFromString(@"supportsOpenCLTextureWriteSwizzles")))
            FAIL("supportsOpenCLTextureWriteSwizzles is NO");
        printf("WRITE_SWIZZLE PASS\n");
        return 0;
    }
}
