// SPDX-License-Identifier: MIT
/* Border colors of the caller's choice, and cube maps filtered inside one face. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define FAIL(...) do { fprintf(stderr, "%s_FAIL ", kName); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } while (0)

static const char *const kName = "SAMPLER_BORDER";
static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Args { array<sampler, 2> s; };\n"
     "kernel void compute_border(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]],\n"
     "    constant Args &a [[buffer(1)]], device float4 *out [[buffer(0)]]) {\n"
     "  out[0] = t.sample(s, float2(-0.5f), level(0.0f));\n"
     "  out[1] = t.sample(s, float2(0.5f), level(0.0f));\n"
     "  out[2] = t.sample(a.s[1], float2(1.5f), level(0.0f));\n"
     "}\n"
     "kernel void integer_border(texture2d<uint> t [[texture(0)]], sampler s [[sampler(0)]],\n"
     "    device uint4 *out [[buffer(0)]]) { out[0] = t.sample(s, float2(-0.5f), level(0.0f)); }\n"
     "kernel void cube(texturecube<float> t [[texture(0)]], sampler s [[sampler(0)]],\n"
     "    device float4 *out [[buffer(0)]]) { out[0] = t.sample(s, float3(1.0f, 0.0f, 0.99f), level(0.0f)); }\n"
     "vertex float4 full(uint i [[vertex_id]]) {\n"
     "  return float4(float2(float((i << 1u) & 2u), float(i & 2u)) * 2.0f - 1.0f, 0.0f, 1.0f); }\n"
     "fragment float4 draw_border(float4 p [[position]], texture2d<float> t [[texture(0)]],\n"
     "    sampler s [[sampler(0)]]) { return t.sample(s, float2(p.x < 2.0f ? -0.5f : 0.5f), level(0.0f)); }\n";

static void set(MTLSamplerDescriptor *d, NSString *key, uint32_t value) {
    SEL sel = NSSelectorFromString([NSString stringWithFormat:@"set%@:", key]);
    if (![d respondsToSelector:sel]) FAIL("the descriptor has no %s", key.UTF8String);
    if ([key hasPrefix:@"force"] || [key hasPrefix:@"Force"]) ((void (*)(id, SEL, BOOL))objc_msgSend)(d, sel, value != 0);
    else if ([key isEqualToString:@"BorderColorSPI"]) ((void (*)(id, SEL, NSUInteger))objc_msgSend)(d, sel, value);
    else ((void (*)(id, SEL, uint32_t))objc_msgSend)(d, sel, value);
}

static MTLSamplerDescriptor *border(const void *color) {
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    d.sAddressMode = d.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
    d.supportArgumentBuffers = YES;
    if (color) {
        set(d, @"BorderColorSPI", 3);
        for (int i = 0; i < 4; ++i)
            set(d, [NSString stringWithFormat:@"CustomBorderColorValue_%d", i], ((const uint32_t *)color)[i]);
    }
    return d;
}

static id<MTLTexture> texture(id<MTLDevice> dev, MTLTextureDescriptor *td) {
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    if (!t) FAIL("no texture");
    return t;
}

static const float *run(id<MTLCommandQueue> q, id<MTLLibrary> lib, NSString *fn, id<MTLTexture> t,
                        id<MTLSamplerState> s, id<MTLBuffer> args) {
    NSError *error = nil;
    id<MTLComputePipelineState> p = [q.device newComputePipelineStateWithFunction:[lib newFunctionWithName:fn] error:&error];
    if (!p) FAIL("%s", error.description.UTF8String);
    static id<MTLBuffer> out;
    out = [q.device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:p];
    [e setTexture:t atIndex:0];
    [e setSamplerState:s atIndex:0];
    [e setBuffer:out offset:0 atIndex:0];
    if (args) [e setBuffer:args offset:0 atIndex:1];
    [e dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) FAIL("%s", cb.error.description.UTF8String);
    return (const float *)out.contents;
}

static void expect(const char *what, const float *got, const float *want) {
    for (int i = 0; i < 4; ++i)
        if (fabsf(got[i] - want[i]) > 0.002f)
            FAIL("%s: (%f, %f, %f, %f), not (%f, %f, %f, %f)", what, got[0], got[1], got[2], got[3],
                 want[0], want[1], want[2], want[3]);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) { fprintf(stderr, "usage: test-sampler-border BUNDLE\n"); return 2; }
        NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
        id<MTLDevice> dev = [bundle load] ? [[[bundle classNamed:@"GarnetDevice"] alloc] init] : nil;
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        if (!lib) FAIL("%s", error.description.UTF8String);
        id<MTLCommandQueue> q = [dev newCommandQueue];

        const float kInside[4] = {1, 1, 1, 1};
        id<MTLTexture> t = texture(dev, [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:1 height:1 mipmapped:NO]);
        [t replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:kInside bytesPerRow:16];
        /* Many colors, so that the table index matters; the first two end up in the argument buffer. */
        NSMutableArray<id<MTLSamplerState>> *keep = [NSMutableArray array];
        id<MTLBuffer> args = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        for (int c = 0; c < 20; ++c) {
            const float color[4] = {0.05f * (float)c, 0.25f, 3.5f - (float)c, 0.125f};
            id<MTLSamplerState> s = [dev newSamplerStateWithDescriptor:border(color)];
            if (!s) FAIL("no sampler");
            [keep addObject:s];
            if (c < 2) ((MTLResourceID *)args.contents)[c] = s.gpuResourceID;
            if (c == 0) continue;
            const float second[4] = {0.05f, 0.25f, 2.5f, 0.125f};
            const float *got = run(q, lib, @"compute_border", t, s, args);
            expect("compute", got, color);
            expect("inside", got + 4, kInside);
            expect("argument buffer", got + 8, second);
        }
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        rd.vertexFunction = [lib newFunctionWithName:@"full"];
        rd.fragmentFunction = [lib newFunctionWithName:@"draw_border"];
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rd error:&error];
        if (!pso) FAIL("%s", error.description.UTF8String);
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:4 height:4 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [dev newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso];
        [e setFragmentTexture:t atIndex:0];
        [e setFragmentSamplerState:keep[7] atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.error) FAIL("%s", cb.error.description.UTF8String);
        float px[16] = {0};
        const float seventh[4] = {0.35f, 0.25f, -3.5f, 0.125f};
        [target getBytes:px bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 1, 4, 1) mipmapLevel:0];
        expect("render", px, seventh);
        expect("render inside", px + 12, kInside);

        /* Without a custom color the border stays transparent black. */
        const float zero[4] = {0};
        expect("default border", run(q, lib, @"compute_border", t, [dev newSamplerStateWithDescriptor:border(NULL)], args), zero);

        /* Integer formats take the bits as they are. */
        const uint32_t ints[4] = {7, 0x80000001u, 12345678, 3};
        id<MTLTexture> u = texture(dev, [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Uint width:1 height:1 mipmapped:NO]);
        [u replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:kInside bytesPerRow:16];
        const uint32_t *gi = (const uint32_t *)run(q, lib, @"integer_border", u,
                                                   [dev newSamplerStateWithDescriptor:border(ints)], nil);
        if (memcmp(gi, ints, 16)) FAIL("integer border %08x %08x %08x %08x", gi[0], gi[1], gi[2], gi[3]);

        /* A sample next to the edge between a white and a black face: blended, or white with seams. */
        id<MTLTexture> cube = texture(dev, [MTLTextureDescriptor
            textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float size:4 mipmapped:NO]);
        float face[4 * 4 * 4];
        for (int f = 0; f < 6; ++f) {
            for (int i = 0; i < 64; ++i) face[i] = f == 0 ? 1.0f : 0.0f;
            [cube replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 slice:f withBytes:face bytesPerRow:64
                  bytesPerImage:256];
        }
        for (int seams = 0; seams < 2; ++seams) {
            MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
            d.minFilter = d.magFilter = MTLSamplerMinMagFilterLinear;
            if (seams) set(d, @"ForceSeamsOnCubemapFiltering", 1);
            const float r = run(q, lib, @"cube", cube, [dev newSamplerStateWithDescriptor:d], nil)[0];
            if (seams ? r != 1.0f : (r < 0.45f || r > 0.6f)) FAIL("cube edge with seams=%d: %f", seams, r);
        }
        for (NSString *name in @[@"supportsCustomBorderColor", @"isCustomBorderColorSupported", @"supportsForceSeamsOnCubemaps"])
            if (!((BOOL (*)(id, SEL))objc_msgSend)(dev, NSSelectorFromString(name))) FAIL("%s is NO", name.UTF8String);
        printf("SAMPLER_BORDER PASS\n");
        return 0;
    }
}
