/* Render passes that repeat, read and overwrite shared surfaces and buffers must give the same pixels whether
 * they are encoded into one command buffer or run one at a time. */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#define CHECK(x, msg) do { if (!(x)) { printf("FAIL %s: %s\n", msg, #x); exit(1); } } while (0)

enum { kWidth = 640, kHeight = 360, kSurfaces = 3, kTargets = 6, kPasses = 40, kRounds = 60 };

static NSString *const kSource = @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Draw { float4 rect, color; };\n"
    "struct V { float4 p [[position]]; float4 c; };\n"
    "static V corner(uint v, uint i, constant Draw *d) {\n"
    "  float2 c = float2(v & 1, v >> 1); V o;\n"
    "  o.p = float4(mix(d[i].rect.xy, d[i].rect.zw, c), 0, 1); o.c = d[i].color; return o; }\n"
    "vertex V vs(uint v [[vertex_id]], uint i [[instance_id]], constant Draw *d [[buffer(0)]]) {\n"
    "  return corner(v, i, d); }\n"
    "vertex V vsStore(uint v [[vertex_id]], uint i [[instance_id]], constant Draw *d [[buffer(0)]],\n"
    "                 device float4 *tints [[buffer(1)]]) {\n"
    "  if (i == 0) tints[v] = d[0].color * (0.5 + 0.125 * float(v));\n"
    "  return corner(v, i, d); }\n"
    "fragment float4 plain(V in [[stage_in]]) { return in.c; }\n"
    "fragment float4 sampled(V in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
    "  uint2 p = (uint2(in.p.xy) + 3) % uint2(t.get_width(), t.get_height());\n"
    "  return float4(t.read(p).rgb * 0.75 + in.c.rgb * 0.25, in.c.a); }\n"
    "fragment float4 tinted(V in [[stage_in]], constant float4 *tints [[buffer(0)]]) {\n"
    "  return float4(tints[uint(in.p.x) & 3].rgb, in.c.a); }\n"
    "fragment float4 self(V in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
    "  return float4(1.0 - t.read(uint2(in.p.xy)).gbr, 1); }\n"
    "fragment float4 fetched(V in [[stage_in]], float4 d [[color(0)]]) { return float4(1.0 - d.brg, 1); }\n";

typedef struct { float rect[4], color[4]; } Draw;
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLRenderPipelineState> plainPso, sampledPso, selfPso, fetchedPso, storePso, tintedPso;
static id<MTLBuffer> tints; /* written by vertex shaders, read by later passes */
static uint32_t rngState;
static uint32_t rnd(uint32_t n) {
    rngState ^= rngState << 13; rngState ^= rngState >> 17; rngState ^= rngState << 5;
    return rngState % n;
}
static float unit(void) { return (float)rnd(256) / 255.0f; }

static id<MTLRenderPipelineState> pipeline(id<MTLLibrary> lib, NSString *vertex, NSString *fragment) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:vertex];
    d.fragmentFunction = [lib newFunctionWithName:fragment];
    MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[0];
    c.pixelFormat = MTLPixelFormatBGRA8Unorm;
    c.blendingEnabled = YES;
    c.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    c.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    NSError *error = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&error];
    CHECK(pso, "pipeline");
    return pso;
}

static void encodePass(id<MTLCommandBuffer> cb, NSArray<id<MTLTexture>> *targets) {
    const uint32_t target = rnd(kTargets);
    uint32_t source = rnd(kTargets + 2);
    if (source == target) source = kTargets;
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = targets[target];
    rp.colorAttachments[0].loadAction = rnd(4) == 0 ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(unit(), unit(), unit(), 1);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    /* 0: reads its own target behind barriers, 1: framebuffer fetch,
     * 2: the vertex shader writes the tints, 3: the fragment shader reads them */
    const uint32_t mode = rnd(8);
    if (mode == 0) source = target;
    [e setRenderPipelineState:mode == 0 ? selfPso : mode == 1 ? fetchedPso : mode == 2 ? storePso :
        mode == 3 ? tintedPso : source < kTargets ? sampledPso : plainPso];
    if (mode == 2) [e setVertexBuffer:tints offset:0 atIndex:1];
    if (mode == 3) [e setFragmentBuffer:tints offset:0 atIndex:0];
    if (source < kTargets) [e setFragmentTexture:targets[source] atIndex:0];
    Draw draws[12];
    const uint32_t count = 1 + rnd(12);
    for (uint32_t i = 0; i < count; ++i) {
        const float x = unit() * 2 - 1, y = unit() * 2 - 1, size = rnd(3) ? 0.03f : 0.9f;
        draws[i] = (Draw){{x, y, x + size, y + size}, {unit(), unit(), unit(), 0.3f + unit() * 0.7f}};
    }
    [e setVertexBytes:draws length:count * sizeof(Draw) atIndex:0];
    for (uint32_t i = 0; i < (mode < 2 ? count : 1); ++i) {
        if (mode == 0) [e memoryBarrierWithScope:MTLBarrierScopeRenderTargets afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4
            instanceCount:mode < 2 ? 1 : count baseInstance:mode < 2 ? i : 0];
    }
    [e endEncoding];
}

static NSData *run(NSArray<id<MTLTexture>> *targets, uint32_t seed, BOOL merged) {
    rngState = seed;
    memset(tints.contents, 0, tints.length);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (id<MTLTexture> t in targets) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = t;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.6, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
    }
    for (int i = 0; i < kPasses; ++i) {
        if (!merged) {
            [cb commit]; [cb waitUntilCompleted];
            CHECK(!cb.error, "single pass");
            cb = [queue commandBuffer];
        }
        encodePass(cb, targets);
    }
    const NSUInteger stride = kWidth * 4, size = stride * kHeight;
    id<MTLBuffer> out = [dev newBufferWithLength:size * kTargets options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    for (NSUInteger i = 0; i < kTargets; ++i)
        [b copyFromTexture:targets[i] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(kWidth, kHeight, 1) toBuffer:out destinationOffset:i * size
    destinationBytesPerRow:stride destinationBytesPerImage:size];
    [b endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    CHECK(!cb.error, "last command buffer");
    return [NSData dataWithBytes:out.contents length:size * kTargets];
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        CHECK(argc > 1 && [[NSBundle bundleWithPath:@(argv[1])] load], "bundle");
        dev = [[NSClassFromString(@"GarnetDevice") alloc] init];
        if ([(id)dev respondsToSelector:sel_registerName("initLimits")])
            ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
        CHECK(dev, "device");
        queue = [dev newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        if (!lib) printf("%s\n", error.localizedDescription.UTF8String);
        CHECK(lib, "library");
        plainPso = pipeline(lib, @"vs", @"plain");
        sampledPso = pipeline(lib, @"vs", @"sampled");
        selfPso = pipeline(lib, @"vs", @"self");
        fetchedPso = pipeline(lib, @"vs", @"fetched");
        storePso = pipeline(lib, @"vsStore", @"plain");
        tintedPso = pipeline(lib, @"vs", @"tinted");
        tints = [dev newBufferWithLength:4 * 16 options:MTLResourceStorageModeShared];
        CHECK(tints, "buffer");
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:kWidth height:kHeight mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModePrivate;
        NSMutableArray<id<MTLTexture>> *targets = [NSMutableArray new];
        for (int i = 0; i < kTargets; ++i) {
            id<MTLTexture> t = nil;
            if (i < kSurfaces) {
                IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{
                    (id)kIOSurfaceWidth: @(kWidth), (id)kIOSurfaceHeight: @(kHeight),
                    (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(kWidth * 4),
                    (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
                CHECK(s, "surface");
                MTLTextureDescriptor *sd = [d copy];
                sd.storageMode = MTLStorageModeShared;
                [dev newTextureWithDescriptor:sd iosurface:s plane:0]; /* imported once seen twice */
                t = [dev newTextureWithDescriptor:sd iosurface:s plane:0];
                CFRelease(s);
            } else {
                t = [dev newTextureWithDescriptor:d];
            }
            CHECK(t, "target");
            [targets addObject:t];
        }
        int bad = 0;
        for (uint32_t round = 1; round <= kRounds; ++round) @autoreleasepool {
            const uint32_t seed = round * 2654435761u | 1u;
            NSData *one = run(targets, seed, NO), *all = run(targets, seed, YES);
            if ([one isEqualToData:all]) continue;
            const uint32_t *a = one.bytes, *b = all.bytes;
            NSUInteger differ = 0, first = NSNotFound;
            for (NSUInteger i = 0; i < one.length / 4; ++i)
                if (a[i] != b[i]) { ++differ; if (first == NSNotFound) first = i; }
            const NSUInteger px = first % (kWidth * kHeight);
            printf("round %u: %lu pixels differ, first in target %lu at (%lu,%lu)\n", round, (unsigned long)differ,
                   (unsigned long)(first / (kWidth * kHeight)), (unsigned long)(px % kWidth), (unsigned long)(px / kWidth));
            ++bad;
        }
        printf("%s: %d of %d rounds differ\n", bad ? "FAIL" : "PASS", bad, kRounds);
        return bad != 0;
    }
}
