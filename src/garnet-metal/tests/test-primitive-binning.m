/* Primitive binning may change the order of the work inside a pass, never its result: every scene
 * must give the same pixels and occlusion counts with GARNET_NATIVE_HW_BINNING=0. */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#define CHECK(x, msg) do { if (!(x)) { printf("FAIL %s: %s\n", msg, #x); exit(1); } } while (0)
enum { W = 1500, H = 900, kTriangles = 6000 };

static NSString *const kSrc = @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct V { float4 p [[position]]; float4 c; float2 u; };\n"
    "static uint mix32(uint x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; return x ^ (x >> 16); }\n"
    "static float rnd(uint x) { return float(mix32(x) >> 8) / 16777216.0; }\n"
    "vertex V v(uint i [[vertex_id]], constant float &size [[buffer(0)]]) {\n"
    "  uint t = i / 3, k = i % 3; V o; float2 c = float2(rnd(t * 7 + 1), rnd(t * 7 + 2)) * 2 - 1;\n"
    "  float2 d = float2(rnd(i * 5 + 11), rnd(i * 5 + 12)) * 2 - 1; o.u = float2(k == 1, k == 2);\n"
    "  o.p = float4(c + d * size, rnd(t * 7 + 3), 1); o.c = float4(rnd(t * 3 + 4), rnd(t * 3 + 5), rnd(t * 3 + 6), 0.25 + 0.5 * rnd(t)); return o; }\n"
    "fragment float4 plain(V i [[stage_in]]) { return i.c; }\n"
    "fragment float4 cut(V i [[stage_in]]) { if (fract(i.u.x * 5) > 0.6) discard_fragment(); return i.c; }\n"
    "struct D { float4 c [[color(0)]]; float z [[depth(any)]]; };\n"
    "fragment D deep(V i [[stage_in]]) { D o; o.c = i.c; o.z = fract(i.p.z + i.u.x * 0.25); return o; }\n"
    "struct M { float4 a [[color(0)]]; float4 b [[color(1)]]; };\n"
    "fragment M two(V i [[stage_in]]) { M o; o.a = i.c; o.b = float4(i.u, i.p.z, 1); return o; }\n";

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> lib;

typedef struct { const char *name, *fragment; int samples; BOOL depth, stencil, blend, coverage, mrt; float size; } Scene;
static const Scene kScenes[] = {
    {"plain", "plain", 1, NO, NO, NO, NO, NO, 0.1f},     {"depth", "plain", 1, YES, NO, NO, NO, NO, 0.1f},
    {"blend", "plain", 1, NO, NO, YES, NO, NO, 0.2f},    {"discard", "cut", 1, YES, NO, NO, NO, NO, 0.1f},
    {"depth export", "deep", 1, YES, NO, NO, NO, NO, 0.1f}, {"stencil", "plain", 1, YES, YES, NO, NO, NO, 0.1f},
    {"msaa", "plain", 4, YES, NO, YES, NO, NO, 0.1f},    {"coverage", "plain", 4, YES, NO, NO, YES, NO, 0.1f},
    {"two targets", "two", 1, YES, NO, NO, NO, YES, 0.1f}, {"tiny", "plain", 1, YES, NO, NO, NO, NO, 0.004f},
    {"no fragment", NULL, 1, YES, NO, NO, NO, NO, 0.1f},
};

static id<MTLTexture> target(MTLPixelFormat f, int samples) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:W height:H mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModePrivate;
    if (samples > 1) { d.textureType = MTLTextureType2DMultisample; d.sampleCount = samples; }
    return [dev newTextureWithDescriptor:d];
}

static void run(const Scene *s) {
    NSError *error = nil;
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"v"];
    pd.fragmentFunction = s->fragment ? [lib newFunctionWithName:@(s->fragment)] : nil;
    pd.rasterSampleCount = s->samples;
    pd.alphaToCoverageEnabled = s->coverage;
    const int colors = s->fragment ? (s->mrt ? 2 : 1) : 0;
    const MTLPixelFormat ds = MTLPixelFormatDepth32Float_Stencil8;
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLTexture> out[3] = {nil, nil, nil};
    for (int i = 0; i < colors; ++i) {
        const MTLPixelFormat f = i ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
        pd.colorAttachments[i].pixelFormat = f;
        pd.colorAttachments[i].blendingEnabled = s->blend;
        pd.colorAttachments[i].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[i].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        out[i] = target(f, 1);
        rp.colorAttachments[i].texture = s->samples > 1 ? target(f, s->samples) : out[i];
        if (s->samples > 1) rp.colorAttachments[i].resolveTexture = out[i];
        rp.colorAttachments[i].loadAction = MTLLoadActionClear;
        rp.colorAttachments[i].storeAction = s->samples > 1 ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
    }
    if (s->depth) {
        pd.depthAttachmentPixelFormat = pd.stencilAttachmentPixelFormat = ds;
        id<MTLTexture> t = target(ds, s->samples);
        if (s->samples == 1) out[2] = t;
        rp.depthAttachment.texture = rp.stencilAttachment.texture = t;
        rp.depthAttachment.loadAction = rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = rp.stencilAttachment.storeAction = MTLStoreActionStore;
    }
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!pso) printf("%s\n", error.description.UTF8String);
    CHECK(pso, s->name);
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionLess;
    dd.depthWriteEnabled = YES;
    if (s->stencil) {
        MTLStencilDescriptor *st = [MTLStencilDescriptor new];
        st.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        dd.frontFaceStencil = dd.backFaceStencil = st;
    }
    id<MTLBuffer> counts = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    rp.visibilityResultBuffer = counts;

    double best = 1e9;
    for (int n = 0; n < 4; ++n) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso];
        if (s->depth) [e setDepthStencilState:[dev newDepthStencilStateWithDescriptor:dd]];
        [e setVertexBytes:&s->size length:4 atIndex:0];
        [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
        for (int d = 0; d < 6; ++d)
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:d * kTriangles / 6 * 3 vertexCount:kTriangles / 6 * 3];
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, s->name);
        best = MIN(best, cb.GPUEndTime - cb.GPUStartTime);
    }
    uint64_t hash = 1469598103934665603ull;
    for (int i = 0; i < 3; ++i) {
        if (!out[i]) continue;
        const NSUInteger row = W * (i == 1 ? 8 : 4) / 256 * 256 + 256;
        id<MTLBuffer> b = [dev newBufferWithLength:row * H options:MTLResourceStorageModeManaged];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:out[i] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(W, H, 1) toBuffer:b destinationOffset:0
     destinationBytesPerRow:row destinationBytesPerImage:row * H
                    options:i == 2 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
        [be synchronizeResource:b];
        [be endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "readback");
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W * (i == 1 ? 8 : 4); x += 4)
                hash = (hash ^ *(const uint32_t *)((const uint8_t *)b.contents + row * y + x)) * 1099511628211ull;
    }
    printf("%-13s %016llx samples %llu\n", s->name, hash, *(const uint64_t *)counts.contents);
    fprintf(stderr, "time %-13s %.3f ms\n", s->name, best * 1e3);
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        CHECK(argc >= 2, "usage: test-primitive-binning BUNDLE");
        if (argc == 2) {
            NSString *cmd = [NSString stringWithFormat:@"'%s' '%s' child", argv[0], argv[1]];
            NSString *text[2];
            for (int i = 0; i < 2; ++i) {
                setenv("GARNET_NATIVE_HW_BINNING", i ? "0" : "1", 1);
                FILE *f = popen(cmd.UTF8String, "r");
                NSMutableData *d = [NSMutableData data];
                char buf[4096];
                for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) [d appendBytes:buf length:n];
                CHECK(pclose(f) == 0, i ? "binning off" : "binning on");
                text[i] = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
            }
            printf("%s", text[0].UTF8String);
            if (![text[0] isEqualToString:text[1]]) printf("without binning:\n%s", text[1].UTF8String);
            CHECK([text[0] isEqualToString:text[1]], "same result with and without binning");
            printf("PASS\n");
            return 0;
        }
        CHECK([[NSBundle bundleWithPath:@(argv[1])] load], "bundle");
        dev = [[NSClassFromString(@"GarnetDevice") alloc] init];
        SEL limits = sel_registerName("initLimits");
        if ([(id)dev respondsToSelector:limits]) ((void (*)(id, SEL))objc_msgSend)(dev, limits);
        CHECK(dev, "device");
        queue = [dev newCommandQueue];
        NSError *error = nil;
        lib = [dev newLibraryWithSource:kSrc options:nil error:&error];
        CHECK(lib, error.description.UTF8String ?: "library");
        for (size_t i = 0; i < sizeof(kScenes) / sizeof(kScenes[0]); ++i) @autoreleasepool { run(&kScenes[i]); }
    }
    return 0;
}
