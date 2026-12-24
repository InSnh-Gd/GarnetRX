// Culling in the vertex stage must not change a single pixel.
//   clang -arch x86_64 -fobjc-arc -framework Foundation -framework Metal -o /tmp/t test-vertex-culling.m && /tmp/t GarnetMetal.bundle
// Pipelines that declare triangle topology cull in the vertex stage; those that leave it unspecified do not.
// Both draw the same scenes, and the images, sample counts and GPU times are compared.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

@interface NSObject (GarnetDevice)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); exit(1); } } while (0)

enum { W = 256, H = 192, Triangles = 600 };

static NSString *const shaders = @
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 p; float4 c; };\n"
    "struct O { float4 p [[position]]; float4 c; uint v [[viewport_array_index]]; };\n"
    "vertex O vs(uint i [[vertex_id]], uint n [[instance_id]], constant V *v [[buffer(0)]], constant uint &views [[buffer(1)]]) {\n"
    "  V x = v[i]; O o; o.p = x.p + float4(n * 0.03 * x.p.w, 0, 0, 0); o.c = x.c; o.v = n % views; return o; }\n"
    "fragment float4 fs(O in [[stage_in]], bool front [[front_facing]]) { return float4(in.c.xyz, front ? 1 : 0.5); }\n";

typedef struct { float p[4], c[4]; } Vertex;

typedef struct {
    MTLCullMode cull;
    MTLWinding winding;
    NSUInteger samples, views, instances;
    BOOL indexed, strip, lines;
} Scene;

static float number(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return (float)(*s >> 8) / 16777216.0f; }

/* Large, tiny, degenerate, off-screen and near-plane crossing triangles of both windings. */
static id<MTLBuffer> geometry(id<MTLDevice> device) {
    id<MTLBuffer> buffer = [device newBufferWithLength:Triangles * 3 * sizeof(Vertex) options:MTLResourceStorageModeShared];
    Vertex *v = buffer.contents;
    uint32_t seed = 7;
    for (int t = 0; t < Triangles; ++t) {
        const int kind = t % 6;
        const float size = kind == 1 ? 0.004f : kind == 2 ? 0.02f : 0.3f;
        const float cx = number(&seed) * (kind == 3 ? 6 : 2) - (kind == 3 ? 3 : 1);
        const float cy = number(&seed) * (kind == 3 ? 6 : 2) - (kind == 3 ? 3 : 1);
        for (int k = 0; k < 3; ++k) {
            Vertex *x = &v[t * 3 + k];
            x->p[3] = kind == 4 ? number(&seed) * 3 - 1 : 1 + number(&seed);
            x->p[0] = (cx + (number(&seed) - 0.5f) * size) * fabsf(x->p[3]);
            x->p[1] = (cy + (number(&seed) - 0.5f) * size) * fabsf(x->p[3]);
            x->p[2] = number(&seed) * fabsf(x->p[3]);
            for (int c = 0; c < 4; ++c) x->c[c] = number(&seed);
        }
        if (kind == 5) v[t * 3 + 2] = v[t * 3 + 1];
    }
    return buffer;
}

static uint64_t render(id<MTLDevice> device, id<MTLRenderPipelineState> pso, id<MTLBuffer> vertices,
                       id<MTLBuffer> indices, Scene s, id<MTLBuffer> image) {
    id<MTLCommandQueue> queue = [device newCommandQueue];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:td], drawn = target;
    td.sampleCount = s.samples;
    if (s.samples > 1) td.textureType = MTLTextureType2DMultisample, drawn = [device newTextureWithDescriptor:td];
    td.pixelFormat = MTLPixelFormatDepth32Float;
    id<MTLTexture> depth = [device newTextureWithDescriptor:td];
    id<MTLBuffer> samples = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawn;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = s.samples > 1 ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
    if (s.samples > 1) pass.colorAttachments[0].resolveTexture = target;
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.visibilityResultBuffer = samples;
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionLess;
    dd.depthWriteEnabled = YES;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:pso];
    [e setDepthStencilState:[device newDepthStencilStateWithDescriptor:dd]];
    [e setCullMode:s.cull];
    [e setFrontFacingWinding:s.winding];
    [e setTriangleFillMode:s.lines ? MTLTriangleFillModeLines : MTLTriangleFillModeFill];
    [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
    /* The second viewport is a different size, so a cull against the wrong one shows. */
    const MTLViewport views[2] = {{0, 0, W, H, 0, 1}, {W / 3, H / 4, W / 2, H / 3, 0, 1}};
    const MTLScissorRect scissors[2] = {{0, 0, W, H}, {W / 3, H / 4, W / 2, H / 3}};
    [e setViewports:views count:s.views];
    [e setScissorRects:scissors count:s.views];
    const uint32_t count = (uint32_t)s.views;
    [e setVertexBuffer:vertices offset:0 atIndex:0];
    [e setVertexBytes:&count length:4 atIndex:1];
    const MTLPrimitiveType type = s.strip ? MTLPrimitiveTypeTriangleStrip : MTLPrimitiveTypeTriangle;
    if (s.indexed) [e drawIndexedPrimitives:type indexCount:Triangles * 3 indexType:MTLIndexTypeUInt16 indexBuffer:indices
                          indexBufferOffset:0 instanceCount:s.instances];
    else [e drawPrimitives:type vertexStart:0 vertexCount:Triangles * 3 instanceCount:s.instances];
    [e endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(W, H, 1) toBuffer:image destinationOffset:0
   destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) fprintf(stderr, "%s\n", cb.error.description.UTF8String);
    CHECK(cb.status == MTLCommandBufferStatusCompleted);
    return *(uint64_t *)samples.contents;
}

static double milliseconds(id<MTLDevice> device, id<MTLRenderPipelineState> pso, id<MTLBuffer> vertices, MTLCullMode cull) {
    id<MTLCommandQueue> queue = [device newCommandQueue];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:td];
    double best = 1e9;
    for (int round = 0; round < 5; ++round) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
        [e setRenderPipelineState:pso];
        [e setCullMode:cull];
        const uint32_t one = 1;
        [e setVertexBuffer:vertices offset:0 atIndex:0];
        [e setVertexBytes:&one length:4 atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:Triangles * 3 instanceCount:5000];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted);
        best = fmin(best, (cb.GPUEndTime - cb.GPUStartTime) * 1000);
    }
    return best;
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    setbuf(stdout, NULL);
    alarm(60);
    @autoreleasepool {
        CHECK([[NSBundle bundleWithPath:@(argv[1])] load]);
        NSError *error = nil;
        id<MTLDevice> device = [NSClassFromString(@"GarnetDevice") createDefaultDeviceWithError:&error];
        CHECK(device);
        id<MTLLibrary> library = [device newLibraryWithSource:shaders options:nil error:&error];
        CHECK(library);
        id<MTLRenderPipelineState> pso[2][2];
        for (int msaa = 0; msaa < 2; ++msaa) for (int culls = 0; culls < 2; ++culls) {
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = [library newFunctionWithName:@"vs"];
            d.fragmentFunction = [library newFunctionWithName:@"fs"];
            d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            d.rasterSampleCount = msaa ? 4 : 1;
            d.inputPrimitiveTopology = culls ? MTLPrimitiveTopologyClassTriangle : MTLPrimitiveTopologyClassUnspecified;
            pso[msaa][culls] = [device newRenderPipelineStateWithDescriptor:d error:&error];
            if (error) fprintf(stderr, "%s\n", error.description.UTF8String);
            CHECK(pso[msaa][culls]);
        }
        id<MTLBuffer> vertices = geometry(device);
        id<MTLBuffer> indices = [device newBufferWithLength:Triangles * 3 * 2 options:MTLResourceStorageModeShared];
        for (int i = 0; i < Triangles * 3; ++i) ((uint16_t *)indices.contents)[i] = (uint16_t)(Triangles * 3 - 1 - i);
        id<MTLBuffer> image[2];
        for (int i = 0; i < 2; ++i) image[i] = [device newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
        int scenes = 0, bad = 0;
        for (int bits = 0; bits < 96; ++bits) {
            Scene s = {(MTLCullMode)(bits % 3), (MTLWinding)(bits / 3 % 2), bits / 6 % 2 ? 4 : 1, bits / 12 % 2 ? 2 : 1,
                       bits / 12 % 2 ? 4 : 1, bits / 24 % 2, bits / 48 % 2, bits % 11 == 10};
            uint64_t samples[2];
            for (int culls = 0; culls < 2; ++culls)
                samples[culls] = render(device, pso[s.samples > 1][culls], vertices, indices, s, image[culls]);
            int differ = 0, lit = 0;
            for (int i = 0; i < W * H; ++i) {
                differ += ((uint32_t *)image[0].contents)[i] != ((uint32_t *)image[1].contents)[i];
                lit += ((uint32_t *)image[0].contents)[i] != 0;
            }
            CHECK(lit > W * H / 20);
            if (differ || samples[0] != samples[1]) {
                printf("FAIL cull=%lu winding=%lu samples=%lu views=%lu indexed=%d strip=%d lines=%d: %d pixels differ, %llu and %llu samples\n",
                       (unsigned long)s.cull, (unsigned long)s.winding, (unsigned long)s.samples, (unsigned long)s.views,
                       s.indexed, s.strip, s.lines, differ, samples[0], samples[1]);
                ++bad;
            }
            ++scenes;
        }
        printf("%d of %d scenes equal\n", scenes - bad, scenes);
        CHECK(!bad);
        for (int cull = 0; cull < 3; cull += 2)
            printf("3M triangles, cull mode %d: %.2f ms without, %.2f ms with culling in the vertex stage\n", cull,
                   milliseconds(device, pso[0][0], vertices, cull), milliseconds(device, pso[0][1], vertices, cull));
        puts("PASS");
    }
    return 0;
}
