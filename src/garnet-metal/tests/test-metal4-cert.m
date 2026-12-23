// Live macOS 26 Metal 4 end-to-end certification harness.
// Build via: bash src/garnet-metal/tests/run-metal-test.sh --build-only metal4-cert <out>
// Run:       GARNET_METAL4=1 <out>/test-metal4-cert [/path/to/GarnetMetal.bundle|--reference|--system]
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <Metal/MTL4AccelerationStructure.h>
#if __has_include(<Metal/MTL4Archive.h>)
#import <Metal/MTL4Archive.h>
#endif
#import <Metal/MTL4ArgumentTable.h>
#import <Metal/MTL4BinaryFunction.h>
#import <Metal/MTL4BinaryFunctionDescriptor.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4CommitFeedback.h>
#import <Metal/MTL4Compiler.h>
#import <Metal/MTL4ComputeCommandEncoder.h>
#import <Metal/MTL4ComputePipeline.h>
#import <Metal/MTL4Counters.h>
#import <Metal/MTL4LibraryDescriptor.h>
#import <Metal/MTL4LibraryFunctionDescriptor.h>
#if __has_include(<Metal/MTL4LinkingDescriptor.h>)
#import <Metal/MTL4LinkingDescriptor.h>
#endif
#if __has_include(<Metal/MTL4PipelineDataSetSerializer.h>)
#import <Metal/MTL4PipelineDataSetSerializer.h>
#endif
#import <Metal/MTL4RenderCommandEncoder.h>
#import <Metal/MTL4RenderPass.h>
#import <Metal/MTL4RenderPipeline.h>
#import <Metal/MTL4SpecializedFunctionDescriptor.h>
#if __has_include(<Metal/MTL4StitchedFunctionDescriptor.h>)
#import <Metal/MTL4StitchedFunctionDescriptor.h>
#endif
#import <Metal/MTLTensor.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <dlfcn.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "garnet_crc.h"

@interface NSObject (GarnetMetal4CertAccelInit)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static void failf(const char *msg) __attribute__((noreturn));
static void failf(const char *msg) {
    fprintf(stderr, "METAL4_CERT_FAIL %s\n", msg);
    _exit(1);
}

static void require_ok(BOOL cond, const char *msg) {
    if (!cond) failf(msg);
}

static BOOL near_u8(uint8_t got, uint8_t expect, uint8_t tol) {
    return got >= (expect > tol ? expect - tol : 0) &&
           got <= (expect <= 255 - tol ? expect + tol : 255);
}

static BOOL near_f(float a, float b) {
    return fabsf(a - b) <= 0.03f;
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

API_AVAILABLE(macos(26.0))
typedef struct {
    __unsafe_unretained id<MTLDevice> device;
    __unsafe_unretained id<MTL4Compiler> compiler;
    __unsafe_unretained id<MTL4CommandQueue> queue;
    __unsafe_unretained id<MTL4CommandAllocator> allocator;
    __unsafe_unretained id<MTLSharedEvent> event;
    uint64_t eventValue;
    BOOL reference;
} CertCtx;

API_AVAILABLE(macos(26.0))
static void cert_commit_and_wait(CertCtx *ctx, const id<MTL4CommandBuffer> *cmds, NSUInteger count) {
    MTL4CommitOptions *opts = [MTL4CommitOptions new];
    dispatch_semaphore_t fbSem = dispatch_semaphore_create(0);
    __block NSError *fbErr = nil;
    [opts addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        if (feedback && feedback.error) fbErr = feedback.error;
        dispatch_semaphore_signal(fbSem);
    }];
    [ctx->queue commit:cmds count:count options:opts];
    const uint64_t next = ++ctx->eventValue;
    [ctx->queue signalEvent:ctx->event value:next];
    require_ok([ctx->event waitUntilSignaledValue:next timeoutMS:10000], "MTLSharedEvent wait timed out");
    require_ok(dispatch_semaphore_wait(fbSem, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
               "MTL4CommitFeedback timed out");
    require_ok(!fbErr, "MTL4CommitFeedback reported error");
    [ctx->allocator reset];
}

// -----------------------------------------------------------------------------
// 1. Placement-Sparse texture & buffer queue mappings
// -----------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
static void test_placement_sparse(CertCtx *ctx) {
    const NSUInteger tileBytes = [ctx->device sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize64];
    const MTLSize tileDim = [ctx->device sparseTileSizeWithTextureType:MTLTextureType2D
                                                           pixelFormat:MTLPixelFormatRGBA8Unorm
                                                           sampleCount:1
                                                        sparsePageSize:MTLSparsePageSize64];
    if (!tileBytes || !tileDim.width || !tileDim.height) {
        puts("METAL4_CERT_SKIP placement_sparse (device reports no 64 KiB sparse tile support)");
        return;
    }

    MTLHeapDescriptor *placeDesc = [MTLHeapDescriptor new];
    placeDesc.type = MTLHeapTypePlacement;
    placeDesc.storageMode = MTLStorageModePrivate;
    placeDesc.size = 16u * tileBytes;
    id<MTLHeap> placementHeap = [ctx->device newHeapWithDescriptor:placeDesc];
    require_ok(placementHeap != nil, "placement heap creation failed");

    MTLHeapDescriptor *sparseDesc = [MTLHeapDescriptor new];
    sparseDesc.type = MTLHeapTypeSparse;
    sparseDesc.storageMode = MTLStorageModePrivate;
    sparseDesc.size = 16u * tileBytes;
    if (!ctx->reference) sparseDesc.sparsePageSize = MTLSparsePageSize64;
    id<MTLHeap> sparseHeap = [ctx->device newHeapWithDescriptor:sparseDesc];
    require_ok(sparseHeap != nil, "sparse heap creation failed");

    const NSUInteger texW = tileDim.width * 4u;
    const NSUInteger texH = tileDim.height * 4u;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:texW height:texH mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> srcTex = [sparseHeap newTextureWithDescriptor:td];
    id<MTLTexture> dstTex = [sparseHeap newTextureWithDescriptor:td];
    require_ok(srcTex && dstTex && srcTex.isSparse && dstTex.isSparse, "sparse texture creation failed");

    NSError *err = nil;
    MTL4LibraryDescriptor *libDesc = [MTL4LibraryDescriptor new];
    libDesc.source =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct TexWrite { uint x, y; float r, g, b, a; };\n"
         "struct TexProbe { float r, g, b, a; uint resident; uint pad0, pad1, pad2; };\n"
         "kernel void sp_tex_write(texture2d<float, access::write> tex [[texture(0)]],\n"
         "                         constant TexWrite &a [[buffer(0)]]) {\n"
         "    tex.write(float4(a.r, a.g, a.b, a.a), uint2(a.x, a.y));\n"
         "}\n"
         "kernel void sp_tex_probe(texture2d<float, access::sample> tex [[texture(0)]],\n"
         "                         constant uint2 &xy [[buffer(0)]],\n"
         "                         device TexProbe *out [[buffer(1)]]) {\n"
         "    sparse_color<float4> sr = tex.sparse_read(xy, 0);\n"
         "    float4 v = sr.value();\n"
         "    out[0] = { v.x, v.y, v.z, v.w, sr.resident() ? 1u : 0u, 0u, 0u, 0u };\n"
         "}\n"
         "kernel void sp_buf_write(device uint *buf [[buffer(0)]], constant uint &val [[buffer(1)]]) {\n"
         "    buf[0] = val;\n"
         "}\n";
    id<MTLLibrary> lib = [ctx->compiler newLibraryWithDescriptor:libDesc error:&err];
    require_ok(lib != nil, "sparse certification MSL compile failed");

    MTL4LibraryFunctionDescriptor *wFn = [MTL4LibraryFunctionDescriptor new];
    wFn.library = lib; wFn.name = @"sp_tex_write";
    MTL4LibraryFunctionDescriptor *pFn = [MTL4LibraryFunctionDescriptor new];
    pFn.library = lib; pFn.name = @"sp_tex_probe";
    MTL4LibraryFunctionDescriptor *bwFn = [MTL4LibraryFunctionDescriptor new];
    bwFn.library = lib; bwFn.name = @"sp_buf_write";

    MTL4ComputePipelineDescriptor *cpDesc = [MTL4ComputePipelineDescriptor new];
    cpDesc.computeFunctionDescriptor = wFn;
    id<MTLComputePipelineState> wPso = [ctx->compiler newComputePipelineStateWithDescriptor:cpDesc compilerTaskOptions:nil error:&err];
    cpDesc.computeFunctionDescriptor = pFn;
    id<MTLComputePipelineState> pPso = [ctx->compiler newComputePipelineStateWithDescriptor:cpDesc compilerTaskOptions:nil error:&err];
    cpDesc.computeFunctionDescriptor = bwFn;
    id<MTLComputePipelineState> bwPso = [ctx->compiler newComputePipelineStateWithDescriptor:cpDesc compilerTaskOptions:nil error:&err];
    require_ok(wPso && pPso && bwPso, "sparse compute PSO creation failed");

    MTL4ArgumentTableDescriptor *atDesc = [MTL4ArgumentTableDescriptor new];
    atDesc.maxBufferBindCount = 4;
    atDesc.maxTextureBindCount = 2;
    id<MTL4ArgumentTable> table = [ctx->device newArgumentTableWithDescriptor:atDesc error:&err];
    id<MTL4CommandBuffer> cmd = [ctx->device newCommandBuffer];
    require_ok(table && cmd, "sparse argument table / cmd creation failed");

    typedef struct { uint32_t x, y; float r, g, b, a; } TexWriteArgs;
    typedef struct { float r, g, b, a; uint32_t resident, p0, p1, p2; } TexProbeOut;

    id<MTLBuffer> wArgBuf = [ctx->device newBufferWithLength:sizeof(TexWriteArgs) options:MTLResourceStorageModeShared];
    id<MTLBuffer> xyBuf = [ctx->device newBufferWithLength:sizeof(uint32_t) * 2 options:MTLResourceStorageModeShared];
    id<MTLBuffer> probeBuf = [ctx->device newBufferWithLength:sizeof(TexProbeOut) options:MTLResourceStorageModeShared];
    require_ok(wArgBuf && xyBuf && probeBuf, "sparse staging buffers failed");

    const uint32_t cx0 = (uint32_t)(tileDim.width / 2u);
    const uint32_t cy0 = (uint32_t)(tileDim.height / 2u);
    const uint32_t cx1 = (uint32_t)(tileDim.width + tileDim.width / 2u);
    const uint32_t cx2 = (uint32_t)(tileDim.width * 2u + tileDim.width / 2u);
    const uint32_t cy1 = (uint32_t)(tileDim.height + tileDim.height / 2u);

    // Map srcTex tile (0,0) -> placementHeap tile 0.
    const MTL4UpdateSparseTextureMappingOperation texMapOp = {
        .mode = MTLSparseTextureMappingModeMap,
        .textureRegion = MTLRegionMake2D(0, 0, 1, 1),
        .textureLevel = 0,
        .textureSlice = 0,
        .heapOffset = 0,
    };
    [ctx->queue updateTextureMappings:srcTex heap:placementHeap operations:&texMapOp count:1];

    // Write red to srcTex tile (0,0) and verify resident read vs unmapped tile (1,0).
    TexWriteArgs wa = { cx0, cy0, 1.0f, 0.0f, 0.0f, 1.0f };
    memcpy(wArgBuf.contents, &wa, sizeof(wa));
    [table setTexture:srcTex.gpuResourceID atIndex:0];
    [table setAddress:wArgBuf.gpuAddress atIndex:0];
    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:wPso];
    [enc setArgumentTable:table];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);

    uint32_t xy[2] = { cx0, cy0 };
    memcpy(xyBuf.contents, xy, sizeof(xy));
    memset(probeBuf.contents, 0, sizeof(TexProbeOut));
    [table setTexture:srcTex.gpuResourceID atIndex:0];
    [table setAddress:xyBuf.gpuAddress atIndex:0];
    [table setAddress:probeBuf.gpuAddress atIndex:1];
    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pPso];
    [enc setArgumentTable:table];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);
    TexProbeOut got;
    memcpy(&got, probeBuf.contents, sizeof(got));
    require_ok(got.resident == 1u && near_f(got.r, 1.0f) && near_f(got.g, 0.0f) && near_f(got.b, 0.0f),
               "mapped sparse texture tile (0,0) failed resident red readback");

    xy[0] = cx1; xy[1] = cy0;
    memcpy(xyBuf.contents, xy, sizeof(xy));
    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pPso];
    [enc setArgumentTable:table];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);
    memcpy(&got, probeBuf.contents, sizeof(got));
    require_ok(got.resident == 0u && near_f(got.r, 0.0f), "unmapped sparse texture tile (1,0) reported resident");

    // Copy mapping from srcTex (0,0) -> dstTex (2,1), then unmap srcTex (0,0).
    const MTL4CopySparseTextureMappingOperation texCopyOp = {
        .sourceRegion = MTLRegionMake2D(0, 0, 1, 1),
        .sourceLevel = 0,
        .sourceSlice = 0,
        .destinationOrigin = MTLOriginMake(2, 1, 0),
        .destinationLevel = 0,
        .destinationSlice = 0,
    };
    [ctx->queue copyTextureMappingsFromTexture:srcTex toTexture:dstTex operations:&texCopyOp count:1];

    const MTL4UpdateSparseTextureMappingOperation texUnmapOp = {
        .mode = MTLSparseTextureMappingModeUnmap,
        .textureRegion = MTLRegionMake2D(0, 0, 1, 1),
        .textureLevel = 0,
        .textureSlice = 0,
        .heapOffset = 0,
    };
    [ctx->queue updateTextureMappings:srcTex heap:nil operations:&texUnmapOp count:1];

    // Verify dstTex (2,1) sees red and srcTex (0,0) is now unmapped.
    xy[0] = cx2; xy[1] = cy1;
    memcpy(xyBuf.contents, xy, sizeof(xy));
    [table setTexture:dstTex.gpuResourceID atIndex:0];
    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pPso];
    [enc setArgumentTable:table];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);
    memcpy(&got, probeBuf.contents, sizeof(got));
    require_ok(got.resident == 1u && near_f(got.r, 1.0f) && near_f(got.g, 0.0f),
               "copied sparse texture tile dstTex(2,1) failed resident red readback");

    xy[0] = cx0; xy[1] = cy0;
    memcpy(xyBuf.contents, xy, sizeof(xy));
    [table setTexture:srcTex.gpuResourceID atIndex:0];
    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pPso];
    [enc setArgumentTable:table];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);
    memcpy(&got, probeBuf.contents, sizeof(got));
    require_ok(got.resident == 0u, "unmapped srcTex(0,0) still reported resident");

    // Placement-sparse buffers: updateBufferMappings + copyBufferMappingsFromBuffer + unmap.
    id<MTLBuffer> spSrcBuf = [ctx->device newBufferWithLength:4u * tileBytes
                                                      options:MTLResourceStorageModePrivate
                                      placementSparsePageSize:MTLSparsePageSize64];
    id<MTLBuffer> spDstBuf = [ctx->device newBufferWithLength:4u * tileBytes
                                                      options:MTLResourceStorageModePrivate
                                      placementSparsePageSize:MTLSparsePageSize64];
    require_ok(spSrcBuf && spDstBuf, "placement-sparse buffer creation failed");

    const MTL4UpdateSparseBufferMappingOperation bufMapOp = {
        .mode = MTLSparseTextureMappingModeMap,
        .bufferRange = NSMakeRange(0, 1),
        .heapOffset = 4,
    };
    [ctx->queue updateBufferMappings:spSrcBuf heap:placementHeap operations:&bufMapOp count:1];

    const uint32_t sentinel = 0xCAFEBABEu;
    id<MTLBuffer> valBuf = [ctx->device newBufferWithBytes:&sentinel length:sizeof(sentinel) options:MTLResourceStorageModeShared];
    id<MTLBuffer> readBuf = [ctx->device newBufferWithLength:sizeof(uint32_t) options:MTLResourceStorageModeShared];
    require_ok(valBuf && readBuf, "sparse buffer test staging failed");
    memset(readBuf.contents, 0, sizeof(uint32_t));

    [table setAddress:spSrcBuf.gpuAddress atIndex:0];
    [table setAddress:valBuf.gpuAddress atIndex:1];
    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:bwPso];
    [enc setArgumentTable:table];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    [enc copyFromBuffer:spSrcBuf sourceOffset:0 toBuffer:readBuf destinationOffset:0 size:sizeof(uint32_t)];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);
    require_ok(((const uint32_t *)readBuf.contents)[0] == sentinel, "sparse buffer write/readback mismatch");

    const MTL4CopySparseBufferMappingOperation bufCopyOp = {
        .sourceRange = NSMakeRange(0, 1),
        .destinationOffset = 2,
    };
    [ctx->queue copyBufferMappingsFromBuffer:spSrcBuf toBuffer:spDstBuf operations:&bufCopyOp count:1];

    const MTL4UpdateSparseBufferMappingOperation bufUnmapOp = {
        .mode = MTLSparseTextureMappingModeUnmap,
        .bufferRange = NSMakeRange(0, 1),
        .heapOffset = 0,
    };
    [ctx->queue updateBufferMappings:spSrcBuf heap:nil operations:&bufUnmapOp count:1];

    memset(readBuf.contents, 0, sizeof(uint32_t));
    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    enc = [cmd computeCommandEncoder];
    [enc copyFromBuffer:spDstBuf sourceOffset:2u * tileBytes toBuffer:readBuf destinationOffset:0 size:sizeof(uint32_t)];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);
    require_ok(((const uint32_t *)readBuf.contents)[0] == sentinel, "copied sparse buffer tile mismatch");

    puts("METAL4_CERT_PASS placement_sparse");
}

// -----------------------------------------------------------------------------
// 2. Multi-command-buffer Suspending / Resuming render pass chaining + readback
// -----------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
static void test_suspending_resuming_render(CertCtx *ctx) {
    NSError *err = nil;
    MTL4LibraryDescriptor *libDesc = [MTL4LibraryDescriptor new];
    libDesc.source =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct QuadArgs { float4 ndcBounds; float4 color; };\n"
         "struct VOut { float4 pos [[position]]; float4 color; };\n"
         "vertex VOut cert_vs(uint vid [[vertex_id]], constant QuadArgs &q [[buffer(0)]]) {\n"
         "    const float2 uv[6] = { {0,0}, {1,0}, {0,1}, {1,0}, {1,1}, {0,1} };\n"
         "    float2 p = mix(q.ndcBounds.xy, q.ndcBounds.zw, uv[vid]);\n"
         "    return { float4(p, 0.0f, 1.0f), q.color };\n"
         "}\n"
         "fragment float4 cert_fs(VOut in [[stage_in]]) { return in.color; }\n";
    id<MTLLibrary> lib = [ctx->compiler newLibraryWithDescriptor:libDesc error:&err];
    require_ok(lib != nil, "render chain MSL compile failed");

    MTL4LibraryFunctionDescriptor *vsFn = [MTL4LibraryFunctionDescriptor new];
    vsFn.library = lib; vsFn.name = @"cert_vs";
    MTL4LibraryFunctionDescriptor *fsFn = [MTL4LibraryFunctionDescriptor new];
    fsFn.library = lib; fsFn.name = @"cert_fs";

    MTL4RenderPipelineDescriptor *rpDesc = [MTL4RenderPipelineDescriptor new];
    rpDesc.vertexFunctionDescriptor = vsFn;
    rpDesc.fragmentFunctionDescriptor = fsFn;
    rpDesc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pso = [ctx->compiler newRenderPipelineStateWithDescriptor:rpDesc compilerTaskOptions:nil error:&err];
    require_ok(pso != nil, "render chain PSO creation failed");

    const NSUInteger W = 32, H = 32;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:W height:H mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [ctx->device newTextureWithDescriptor:td];
    require_ok(rt != nil, "render chain target texture failed");

    typedef struct { float x0, y0, x1, y1, r, g, b, a; } QuadArgs;
    // Metal NDC: x in [-1,1] left->right, y in [-1,1] bottom->top (pixel y=0 is top y=+1).
    const QuadArgs quads[3] = {
        { -1.0f, -1.0f,  0.0f,  1.0f, 1.0f, 0.0f, 0.0f, 1.0f }, // left half: red
        {  0.0f,  0.0f,  1.0f,  1.0f, 0.0f, 1.0f, 0.0f, 1.0f }, // top-right: green
        {  0.0f, -1.0f,  1.0f,  0.0f, 0.0f, 0.0f, 1.0f, 1.0f }, // bottom-right: blue
    };
    id<MTLBuffer> qBufs[3];
    id<MTL4CommandBuffer> cbs[3];
    for (int i = 0; i < 3; ++i) {
        qBufs[i] = [ctx->device newBufferWithBytes:&quads[i] length:sizeof(QuadArgs) options:MTLResourceStorageModeShared];
        cbs[i] = [ctx->device newCommandBuffer];
        require_ok(qBufs[i] && cbs[i], "render chain buffer/cb creation failed");
    }

    MTL4ArgumentTableDescriptor *atDesc = [MTL4ArgumentTableDescriptor new];
    atDesc.maxBufferBindCount = 1;
    id<MTL4ArgumentTable> table = [ctx->device newArgumentTableWithDescriptor:atDesc error:&err];
    require_ok(table != nil, "render chain arg table failed");

    MTL4RenderPassDescriptor *rpd = [MTL4RenderPassDescriptor new];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

    const MTL4RenderEncoderOptions chainOpts[3] = {
        MTL4RenderEncoderOptionSuspending,
        MTL4RenderEncoderOptionResuming | MTL4RenderEncoderOptionSuspending,
        MTL4RenderEncoderOptionResuming,
    };
    for (int i = 0; i < 3; ++i) {
        [cbs[i] beginCommandBufferWithAllocator:ctx->allocator];
        id<MTL4RenderCommandEncoder> ren = [cbs[i] renderCommandEncoderWithDescriptor:rpd options:chainOpts[i]];
        require_ok(ren != nil, "renderCommandEncoderWithDescriptor:options: returned nil");
        [ren setRenderPipelineState:pso];
        [table setAddress:qBufs[i].gpuAddress atIndex:0];
        [ren setArgumentTable:table atStages:MTLRenderStageVertex];
        [ren drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [ren endEncoding];
        [cbs[i] endCommandBuffer];
    }
    cert_commit_and_wait(ctx, cbs, 3);

    const NSUInteger bpr = 256u;
    id<MTLBuffer> readback = [ctx->device newBufferWithLength:bpr * H options:MTLResourceStorageModeShared];
    require_ok(readback != nil, "render chain readback buffer failed");
    memset(readback.contents, 0, bpr * H);
    [cbs[0] beginCommandBufferWithAllocator:ctx->allocator];
    id<MTL4ComputeCommandEncoder> blit = [cbs[0] computeCommandEncoder];
    [blit copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(W, H, 1)
                 toBuffer:readback destinationOffset:0 destinationBytesPerRow:bpr destinationBytesPerImage:bpr * H];
    [blit endEncoding];
    [cbs[0] endCommandBuffer];
    cert_commit_and_wait(ctx, &cbs[0], 1);

    const uint8_t *px = readback.contents;
    const uint8_t *pLeft  = px + 4u * bpr + 4u * 4u;
    const uint8_t *pTopR  = px + 4u * bpr + 24u * 4u;
    const uint8_t *pBotR  = px + 24u * bpr + 24u * 4u;
    require_ok(near_u8(pLeft[0], 255, 2) && near_u8(pLeft[1], 0, 2) && near_u8(pLeft[2], 0, 2),
               "render chain left-half red pixel missing (resuming re-cleared?)");
    require_ok(near_u8(pTopR[0], 0, 2) && near_u8(pTopR[1], 255, 2) && near_u8(pTopR[2], 0, 2),
               "render chain top-right green pixel missing");
    require_ok(near_u8(pBotR[0], 0, 2) && near_u8(pBotR[1], 0, 2) && near_u8(pBotR[2], 255, 2),
               "render chain bottom-right blue pixel missing");

    // Verify unbalanced single Suspending commit fails closed on Garnet.
    if (!ctx->reference) {
        [cbs[0] beginCommandBufferWithAllocator:ctx->allocator];
        id<MTL4RenderCommandEncoder> badRen = [cbs[0] renderCommandEncoderWithDescriptor:rpd options:MTL4RenderEncoderOptionSuspending];
        require_ok(badRen != nil, "unbalanced suspending encoder creation failed");
        [badRen endEncoding];
        [cbs[0] endCommandBuffer];
        BOOL rejected = NO;
        @try { [ctx->queue commit:&cbs[0] count:1]; }
        @catch (NSException *ex) { rejected = [ex.name isEqualToString:NSInvalidArgumentException]; }
        require_ok(rejected, "unbalanced Suspending commit was not rejected");
        [ctx->allocator reset];
    }

    puts("METAL4_CERT_PASS suspending_resuming_render");
}

// -----------------------------------------------------------------------------
// 3. GRBA v2 MTL4Archive & MTL4PipelineDataSetSerializer round-trip + foreign slice rejection
// -----------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
static void test_archive_and_serializer(CertCtx *ctx) {
#if __has_include(<Metal/MTL4Archive.h>) && __has_include(<Metal/MTL4PipelineDataSetSerializer.h>)
    NSError *err = nil;
    MTL4PipelineDataSetSerializerDescriptor *serDesc = [MTL4PipelineDataSetSerializerDescriptor new];
    serDesc.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureDescriptors |
                            MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
    id<MTL4PipelineDataSetSerializer> serializer =
        [ctx->device newPipelineDataSetSerializerWithDescriptor:serDesc];
    require_ok(serializer != nil, "newPipelineDataSetSerializerWithDescriptor failed");

    MTL4CompilerDescriptor *compDesc = [MTL4CompilerDescriptor new];
    compDesc.label = @"cert-serializer-compiler";
    compDesc.pipelineDataSetSerializer = serializer;
    id<MTL4Compiler> serCompiler = [ctx->device newCompilerWithDescriptor:compDesc error:&err];
    require_ok(serCompiler != nil, "serializer-backed MTL4Compiler creation failed");

    MTL4LibraryDescriptor *libDesc = [MTL4LibraryDescriptor new];
    libDesc.source =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "kernel void cert_add13(const device uint *in [[buffer(0)]], device uint *out [[buffer(1)]]) {\n"
         "    out[0] = in[0] + 13u;\n"
         "}\n";
    id<MTLLibrary> lib = [serCompiler newLibraryWithDescriptor:libDesc error:&err];
    require_ok(lib != nil, "archive test MSL compile failed");

    MTL4LibraryFunctionDescriptor *fnDesc = [MTL4LibraryFunctionDescriptor new];
    fnDesc.library = lib; fnDesc.name = @"cert_add13";
    MTL4ComputePipelineDescriptor *cpDesc = [MTL4ComputePipelineDescriptor new];
    cpDesc.computeFunctionDescriptor = fnDesc;
    id<MTLComputePipelineState> pso0 = [serCompiler newComputePipelineStateWithDescriptor:cpDesc compilerTaskOptions:nil error:&err];
    require_ok(pso0 != nil, "serializer compute PSO build failed");

    MTL4BinaryFunctionDescriptor *bfDesc = [MTL4BinaryFunctionDescriptor new];
    bfDesc.name = @"cert_add13.bin";
    bfDesc.functionDescriptor = fnDesc;
    id<MTL4BinaryFunction> binFn = [serCompiler newBinaryFunctionWithDescriptor:bfDesc compilerTaskOptions:nil error:&err];
    require_ok(binFn != nil, "serializer binary function build failed");

    NSData *scriptData = [serializer serializeAsPipelinesScriptWithError:&err];
    require_ok(scriptData && scriptData.length > 0, "serializeAsPipelinesScriptWithError returned empty");

    NSString *basePath = [NSTemporaryDirectory() stringByAppendingPathComponent:
        [NSString stringWithFormat:@"garnet-cert-arch-%d.grba", (int)getpid()]];
    NSURL *archURL = [NSURL fileURLWithPath:basePath];
    BOOL flushed = [serializer serializeAsArchiveAndFlushToURL:archURL error:&err];
    require_ok(flushed, "serializeAsArchiveAndFlushToURL failed");

    NSData *rawArchive = [NSData dataWithContentsOfURL:archURL];
    require_ok(rawArchive && rawArchive.length >= 128, "flushed archive is unexpectedly small");
    if (!ctx->reference) {
        const uint8_t *hdr = rawArchive.bytes;
        uint32_t fmtVer = 0;
        memcpy(&fmtVer, hdr + 4, sizeof(fmtVer));
        /* v2 is the older backend's container, v4 the native one. */
        require_ok(memcmp(hdr, "GRBA", 4) == 0 && (fmtVer == 2u || fmtVer == 4u), "archive magic/version is not GRBA");
    }

    // Reopen archive and build pipeline both via archive lookup and direct archive creation.
    id<MTL4Archive> archive = [ctx->device newArchiveWithURL:archURL error:&err];
    require_ok(archive != nil, "newArchiveWithURL failed on valid flushed archive");

    MTL4CompilerTaskOptions *lookupOpts = [MTL4CompilerTaskOptions new];
    lookupOpts.lookupArchives = @[archive];
    id<MTLComputePipelineState> psoLookup =
        [ctx->compiler newComputePipelineStateWithDescriptor:cpDesc compilerTaskOptions:lookupOpts error:&err];
    id<MTLComputePipelineState> psoDirect =
        [archive newComputePipelineStateWithDescriptor:cpDesc error:&err];
    require_ok(psoLookup && psoDirect, "archive round-trip PSO creation failed");

    const uint32_t seed = 29u;
    id<MTLBuffer> inBuf = [ctx->device newBufferWithBytes:&seed length:sizeof(seed) options:MTLResourceStorageModeShared];
    id<MTLBuffer> outBuf = [ctx->device newBufferWithLength:sizeof(uint32_t) options:MTLResourceStorageModeShared];
    MTL4ArgumentTableDescriptor *atDesc = [MTL4ArgumentTableDescriptor new];
    atDesc.maxBufferBindCount = 2;
    id<MTL4ArgumentTable> table = [ctx->device newArgumentTableWithDescriptor:atDesc error:&err];
    id<MTL4CommandBuffer> cmd = [ctx->device newCommandBuffer];
    require_ok(inBuf && outBuf && table && cmd, "archive GPU test setup failed");

    memset(outBuf.contents, 0, sizeof(uint32_t));
    [table setAddress:inBuf.gpuAddress atIndex:0];
    [table setAddress:outBuf.gpuAddress atIndex:1];
    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:psoDirect];
    [enc setArgumentTable:table];
    [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);
    require_ok(((const uint32_t *)outBuf.contents)[0] == 42u, "archive-loaded compute PSO output mismatch");

    // Foreign slice fail-closed rejection: mutated device_id with recomputed archive CRC32, plus foreign magic.
    NSString *foreignSlicePath = [basePath stringByAppendingString:@".foreign-slice"];
    NSString *foreignMagicPath = [basePath stringByAppendingString:@".foreign-magic"];
    if (!ctx->reference) {
        NSMutableData *mut = [rawArchive mutableCopy];
        uint8_t *b = mut.mutableBytes;
        // Flip device_id inside rdna4ba_fingerprint_t (header offset 28) and recompute whole-archive CRC32 (offset 124).
        b[28] ^= 0x5Au;
        uint32_t crc = rdna4crc32(0u, b, 124u);
        if (mut.length > 128u) crc = rdna4crc32(crc, b + 128u, mut.length - 128u);
        memcpy(b + 124u, &crc, sizeof(crc));
        require_ok([mut writeToFile:foreignSlicePath atomically:YES], "failed writing foreign slice test file");
        err = nil;
        id<MTL4Archive> badSlice = [ctx->device newArchiveWithURL:[NSURL fileURLWithPath:foreignSlicePath] error:&err];
        require_ok(badSlice == nil && err != nil, "foreign GPU slice GRBA archive was not rejected");
    }
    uint8_t fakeForeign[256];
    memset(fakeForeign, 0, sizeof(fakeForeign));
    memcpy(fakeForeign, "MTLB", 4);
    require_ok([[NSData dataWithBytes:fakeForeign length:sizeof(fakeForeign)] writeToFile:foreignMagicPath atomically:YES],
               "failed writing foreign magic test file");
    err = nil;
    id<MTL4Archive> badMagic = [ctx->device newArchiveWithURL:[NSURL fileURLWithPath:foreignMagicPath] error:&err];
    require_ok(badMagic == nil && err != nil, "foreign non-GRBA archive was not rejected");

    unlink(basePath.UTF8String);
    unlink(foreignSlicePath.UTF8String);
    unlink(foreignMagicPath.UTF8String);
    puts("METAL4_CERT_PASS archive_and_serializer");
#else
    (void)ctx;
    puts("METAL4_CERT_SKIP archive_and_serializer (SDK lacks MTL4Archive/MTL4PipelineDataSetSerializer headers)");
#endif
}

// -----------------------------------------------------------------------------
// 4. MTL4Compiler stitched functions, static/dynamic linking, and render specialization
// -----------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
static void test_compiler_linking_stitching_specialization(CertCtx *ctx) {
    NSError *err = nil;

    // 4a. Stitched function + dynamic linking (functionHandleWithBinaryFunction:) + static linking.
#if __has_include(<Metal/MTL4LinkingDescriptor.h>) && __has_include(<Metal/MTL4StitchedFunctionDescriptor.h>)
    {
        MTL4LibraryDescriptor *libDesc = [MTL4LibraryDescriptor new];
        libDesc.source =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "[[stitchable]] uint cert_add7(uint x) { return x + 7u; }\n"
             "[[stitchable]] uint cert_mul3(uint x) { return x * 3u; }\n"
             "[[visible]] uint cert_bias(uint x) { return x + 2u; }\n"
             "kernel void cert_vft_dispatch(const device uint *in [[buffer(0)]],\n"
             "                              device uint *out [[buffer(1)]],\n"
             "                              visible_function_table<uint(uint)> tbl [[buffer(2)]],\n"
             "                              uint gid [[thread_position_in_grid]]) {\n"
             "    out[gid] = tbl[gid](in[gid]);\n"
             "}\n";
        id<MTLLibrary> lib = [ctx->compiler newLibraryWithDescriptor:libDesc error:&err];
        require_ok(lib != nil, "linking/stitching MSL compile failed");

        MTL4LibraryFunctionDescriptor *add7Desc = [MTL4LibraryFunctionDescriptor new];
        add7Desc.library = lib; add7Desc.name = @"cert_add7";
        MTL4LibraryFunctionDescriptor *mul3Desc = [MTL4LibraryFunctionDescriptor new];
        mul3Desc.library = lib; mul3Desc.name = @"cert_mul3";
        MTL4LibraryFunctionDescriptor *biasDesc = [MTL4LibraryFunctionDescriptor new];
        biasDesc.library = lib; biasDesc.name = @"cert_bias";
        MTL4LibraryFunctionDescriptor *kernDesc = [MTL4LibraryFunctionDescriptor new];
        kernDesc.library = lib; kernDesc.name = @"cert_vft_dispatch";

        MTLFunctionStitchingInputNode *arg0 = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:0];
        MTLFunctionStitchingFunctionNode *nAdd =
            [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"cert_add7" arguments:@[arg0] controlDependencies:@[]];
        MTLFunctionStitchingFunctionNode *nMul =
            [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"cert_mul3" arguments:@[nAdd] controlDependencies:@[]];
        MTLFunctionStitchingGraph *graph =
            [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"cert_stitched"
                                                              nodes:@[nAdd, nMul]
                                                         outputNode:nMul
                                                         attributes:@[]];
        MTL4StitchedFunctionDescriptor *stitchedDesc = [MTL4StitchedFunctionDescriptor new];
        stitchedDesc.functionGraph = graph;
        stitchedDesc.functionDescriptors = @[add7Desc, mul3Desc];

        MTL4BinaryFunctionDescriptor *bfVisDesc = [MTL4BinaryFunctionDescriptor new];
        bfVisDesc.name = @"cert_bias.bin";
        bfVisDesc.functionDescriptor = biasDesc;
        bfVisDesc.options = MTL4BinaryFunctionOptionPipelineIndependent;
        id<MTL4BinaryFunction> binVis =
            [ctx->compiler newBinaryFunctionWithDescriptor:bfVisDesc compilerTaskOptions:nil error:&err];
        require_ok(binVis != nil, "pipeline-independent binary visible function failed");

        MTL4BinaryFunctionDescriptor *bfStitchDesc = [MTL4BinaryFunctionDescriptor new];
        bfStitchDesc.name = @"cert_stitched.bin";
        bfStitchDesc.functionDescriptor = stitchedDesc;
        bfStitchDesc.options = MTL4BinaryFunctionOptionPipelineIndependent;
        id<MTL4BinaryFunction> binStitched =
            [ctx->compiler newBinaryFunctionWithDescriptor:bfStitchDesc compilerTaskOptions:nil error:&err];
        require_ok(binStitched != nil, "pipeline-independent binary stitched function failed");

        MTL4ComputePipelineDescriptor *dynCp = [MTL4ComputePipelineDescriptor new];
        dynCp.computeFunctionDescriptor = kernDesc;
        dynCp.supportBinaryLinking = YES;
        MTL4PipelineStageDynamicLinkingDescriptor *dynLink = [MTL4PipelineStageDynamicLinkingDescriptor new];
        dynLink.binaryLinkedFunctions = @[binVis, binStitched];
        id<MTLComputePipelineState> dynPso =
            [ctx->compiler newComputePipelineStateWithDescriptor:dynCp
                                        dynamicLinkingDescriptor:dynLink
                                             compilerTaskOptions:nil
                                                           error:&err];
        require_ok(dynPso != nil, "dynamic-linked Metal 4 compute PSO failed");

        id<MTLFunctionHandle> hVis = [dynPso functionHandleWithBinaryFunction:binVis];
        id<MTLFunctionHandle> hStitch = [dynPso functionHandleWithBinaryFunction:binStitched];
        require_ok(hVis != nil, "functionHandleWithBinaryFunction: cert_bias.bin returned nil");
        require_ok(hStitch != nil, "functionHandleWithBinaryFunction: cert_stitched.bin returned nil");

        MTLVisibleFunctionTableDescriptor *vftDesc = [MTLVisibleFunctionTableDescriptor new];
        vftDesc.functionCount = 2;
        id<MTLVisibleFunctionTable> vft = [dynPso newVisibleFunctionTableWithDescriptor:vftDesc];
        require_ok(vft != nil, "newVisibleFunctionTableWithDescriptor failed");
        [vft setFunction:hVis atIndex:0];
        [vft setFunction:hStitch atIndex:1];

        const uint32_t inputs[2] = { 40u, 10u };
        id<MTLBuffer> inBuf = [ctx->device newBufferWithBytes:inputs length:sizeof(inputs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [ctx->device newBufferWithLength:sizeof(inputs) options:MTLResourceStorageModeShared];
        id<MTLCommandQueue> legacyQ = [ctx->device newCommandQueue];
        require_ok(inBuf && outBuf && legacyQ, "VFT execution setup failed");
        memset(outBuf.contents, 0, sizeof(inputs));

        id<MTLCommandBuffer> cb = [legacyQ commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:dynPso];
        [ce setBuffer:inBuf offset:0 atIndex:0];
        [ce setBuffer:outBuf offset:0 atIndex:1];
        [ce setVisibleFunctionTable:vft atBufferIndex:2];
        [ce dispatchThreads:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(2, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require_ok(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "dynamic-linked VFT GPU dispatch failed");
        const uint32_t *got = outBuf.contents;
        require_ok(got[0] == 42u && got[1] == 51u, "dynamic-linked / stitched VFT output mismatch");

        // Static linking check via MTL4StaticLinkingDescriptor.
        MTL4StaticLinkingDescriptor *staticLink = [MTL4StaticLinkingDescriptor new];
        staticLink.functionDescriptors = @[biasDesc];
        MTL4ComputePipelineDescriptor *statCp = [MTL4ComputePipelineDescriptor new];
        statCp.computeFunctionDescriptor = kernDesc;
        statCp.staticLinkingDescriptor = staticLink;
        id<MTLComputePipelineState> statPso =
            [ctx->compiler newComputePipelineStateWithDescriptor:statCp compilerTaskOptions:nil error:&err];
        require_ok(statPso != nil, "static-linked Metal 4 compute PSO failed");
        id<MTLFunction> rawBias = [lib newFunctionWithName:@"cert_bias"];
        id<MTLFunctionHandle> hStat = [statPso functionHandleWithFunction:rawBias];
        require_ok(hStat != nil, "static-linked functionHandleWithFunction: returned nil");
        MTLVisibleFunctionTableDescriptor *vft1Desc = [MTLVisibleFunctionTableDescriptor new];
        vft1Desc.functionCount = 1;
        id<MTLVisibleFunctionTable> vft1 = [statPso newVisibleFunctionTableWithDescriptor:vft1Desc];
        [vft1 setFunction:hStat atIndex:0];
        memset(outBuf.contents, 0, sizeof(inputs));
        cb = [legacyQ commandBuffer];
        ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:statPso];
        [ce setBuffer:inBuf offset:0 atIndex:0];
        [ce setBuffer:outBuf offset:0 atIndex:1];
        [ce setVisibleFunctionTable:vft1 atBufferIndex:2];
        [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require_ok(cb.status == MTLCommandBufferStatusCompleted && !cb.error && ((const uint32_t *)outBuf.contents)[0] == 42u,
                   "static-linked VFT GPU output mismatch");
    }
#endif

    // 4b. Render pipeline specialization via newRenderPipelineStateBySpecializationWithDescriptor:pipeline:error:.
    {
        MTL4LibraryDescriptor *rLibDesc = [MTL4LibraryDescriptor new];
        rLibDesc.source =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "constant float4 kColor [[function_constant(0)]];\n"
             "vertex float4 cert_spec_vs(uint vid [[vertex_id]]) {\n"
             "    const float2 p[3] = { {-1, -1}, {3, -1}, {-1, 3} };\n"
             "    return float4(p[vid], 0.0f, 1.0f);\n"
             "}\n"
             "fragment float4 cert_spec_fs_base() { return float4(0.25f, 0.5f, 0.75f, 1.0f); }\n"
             "fragment float4 cert_spec_fs_const() { return kColor; }\n";
        id<MTLLibrary> rLib = [ctx->compiler newLibraryWithDescriptor:rLibDesc error:&err];
        require_ok(rLib != nil, "render specialization MSL compile failed");

        MTL4LibraryFunctionDescriptor *vsFn = [MTL4LibraryFunctionDescriptor new];
        vsFn.library = rLib; vsFn.name = @"cert_spec_vs";
        MTL4LibraryFunctionDescriptor *fsBase = [MTL4LibraryFunctionDescriptor new];
        fsBase.library = rLib; fsBase.name = @"cert_spec_fs_base";
        MTL4LibraryFunctionDescriptor *fsConst = [MTL4LibraryFunctionDescriptor new];
        fsConst.library = rLib; fsConst.name = @"cert_spec_fs_const";

        MTL4RenderPipelineDescriptor *baseDesc = [MTL4RenderPipelineDescriptor new];
        baseDesc.vertexFunctionDescriptor = vsFn;
        baseDesc.fragmentFunctionDescriptor = fsBase;
        baseDesc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> basePso =
            [ctx->compiler newRenderPipelineStateWithDescriptor:baseDesc compilerTaskOptions:nil error:&err];
        require_ok(basePso != nil, "base render PSO for specialization failed");

        const float specColor[4] = { 0.75f, 0.25f, 0.5f, 1.0f };
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        [fcv setConstantValue:specColor type:MTLDataTypeFloat4 atIndex:0];
        MTL4SpecializedFunctionDescriptor *specFn = [MTL4SpecializedFunctionDescriptor new];
        specFn.functionDescriptor = fsConst;
        specFn.constantValues = fcv;

        MTL4RenderPipelineDescriptor *specDesc = [MTL4RenderPipelineDescriptor new];
        specDesc.fragmentFunctionDescriptor = specFn;
        specDesc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> specPso =
            [ctx->compiler newRenderPipelineStateBySpecializationWithDescriptor:specDesc pipeline:basePso error:&err];
        require_ok(specPso != nil, "newRenderPipelineStateBySpecializationWithDescriptor failed");

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:4 height:4 mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> rt = [ctx->device newTextureWithDescriptor:td];
        id<MTLBuffer> readback = [ctx->device newBufferWithLength:256u * 4u options:MTLResourceStorageModeShared];
        id<MTL4CommandBuffer> cmd = [ctx->device newCommandBuffer];
        require_ok(rt && readback && cmd, "render specialization resources failed");

        MTL4RenderPassDescriptor *rpd = [MTL4RenderPassDescriptor new];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

        [cmd beginCommandBufferWithAllocator:ctx->allocator];
        id<MTL4RenderCommandEncoder> ren = [cmd renderCommandEncoderWithDescriptor:rpd];
        [ren setRenderPipelineState:specPso];
        [ren drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [ren endEncoding];
        id<MTL4ComputeCommandEncoder> blit = [cmd computeCommandEncoder];
        [blit barrierAfterQueueStages:MTLStageFragment beforeStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
        [blit copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(4, 4, 1)
                     toBuffer:readback destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:1024];
        [blit endEncoding];
        [cmd endCommandBuffer];
        cert_commit_and_wait(ctx, &cmd, 1);

        const uint8_t *px = readback.contents;
        require_ok(near_u8(px[0], 191, 2) && near_u8(px[1], 64, 2) && near_u8(px[2], 128, 2),
                   "specialized render PSO pixel readback mismatch");
    }

    puts("METAL4_CERT_PASS compiler_linking_stitching_specialization");
}

// -----------------------------------------------------------------------------
// 5. MTL4AccelerationStructureMotionCurveGeometryDescriptor & indirect motion TLAS clamping
// -----------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
static void test_motion_curve_and_indirect_motion_tlas(CertCtx *ctx) {
    if (!ctx->device.supportsRaytracing || !ctx->device.supportsPrimitiveMotionBlur) {
        puts("METAL4_CERT_SKIP motion_curve_and_indirect_motion_tlas (device lacks RT motion blur)");
        return;
    }
    Class mcCls = objc_getClass("MTL4AccelerationStructureMotionCurveGeometryDescriptor");
    if (!mcCls) {
        puts("METAL4_CERT_SKIP motion_curve_and_indirect_motion_tlas (SDK lacks motion curve descriptor)");
        return;
    }

    const float cp0[12] = { -1.0f, 0.0f, 0.0f,  0.0f, 0.5f, 0.0f,  1.0f, 0.0f, 0.0f,  2.0f, 0.5f, 0.0f };
    const float cp1[12] = { -0.5f, 0.0f, 0.0f,  0.5f, 0.5f, 0.0f,  1.5f, 0.0f, 0.0f,  2.5f, 0.5f, 0.0f };
    const float rad[4]  = { 0.2f, 0.25f, 0.25f, 0.2f };
    const uint32_t idx[2] = { 0u, 1u };

    id<MTLBuffer> cpBuf0 = [ctx->device newBufferWithBytes:cp0 length:sizeof(cp0) options:MTLResourceStorageModeShared];
    id<MTLBuffer> cpBuf1 = [ctx->device newBufferWithBytes:cp1 length:sizeof(cp1) options:MTLResourceStorageModeShared];
    id<MTLBuffer> radBuf0 = [ctx->device newBufferWithBytes:rad length:sizeof(rad) options:MTLResourceStorageModeShared];
    id<MTLBuffer> radBuf1 = [ctx->device newBufferWithBytes:rad length:sizeof(rad) options:MTLResourceStorageModeShared];
    id<MTLBuffer> idxBuf = [ctx->device newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
    require_ok(cpBuf0 && cpBuf1 && radBuf0 && radBuf1 && idxBuf, "motion curve buffer creation failed");

    const MTL4BufferRange cpTable[2]  = { {cpBuf0.gpuAddress, cpBuf0.length}, {cpBuf1.gpuAddress, cpBuf1.length} };
    const MTL4BufferRange radTable[2] = { {radBuf0.gpuAddress, radBuf0.length}, {radBuf1.gpuAddress, radBuf1.length} };
    id<MTLBuffer> cpTabBuf = [ctx->device newBufferWithBytes:cpTable length:sizeof(cpTable) options:MTLResourceStorageModeShared];
    id<MTLBuffer> radTabBuf = [ctx->device newBufferWithBytes:radTable length:sizeof(radTable) options:MTLResourceStorageModeShared];
    require_ok(cpTabBuf && radTabBuf, "motion curve keyframe table buffers failed");

    id curveGeom = [mcCls new];
    ((void (*)(id, SEL, MTL4BufferRange))objc_msgSend)(curveGeom, sel_registerName("setControlPointBuffers:"),
        (MTL4BufferRange){cpTabBuf.gpuAddress, cpTabBuf.length});
    ((void (*)(id, SEL, MTL4BufferRange))objc_msgSend)(curveGeom, sel_registerName("setRadiusBuffers:"),
        (MTL4BufferRange){radTabBuf.gpuAddress, radTabBuf.length});
    ((void (*)(id, SEL, MTL4BufferRange))objc_msgSend)(curveGeom, sel_registerName("setIndexBuffer:"),
        (MTL4BufferRange){idxBuf.gpuAddress, idxBuf.length});
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(curveGeom, sel_registerName("setControlPointCount:"), 4u);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(curveGeom, sel_registerName("setControlPointStride:"), 12u);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(curveGeom, sel_registerName("setControlPointFormat:"), MTLAttributeFormatFloat3);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(curveGeom, sel_registerName("setRadiusFormat:"), MTLAttributeFormatFloat);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(curveGeom, sel_registerName("setRadiusStride:"), 4u);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(curveGeom, sel_registerName("setIndexType:"), MTLIndexTypeUInt32);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(curveGeom, sel_registerName("setSegmentCount:"), 2u);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(curveGeom, sel_registerName("setSegmentControlPointCount:"), 2u);
    ((void (*)(id, SEL, NSInteger))objc_msgSend)(curveGeom, sel_registerName("setCurveType:"), MTLCurveTypeRound);
    ((void (*)(id, SEL, NSInteger))objc_msgSend)(curveGeom, sel_registerName("setCurveBasis:"), MTLCurveBasisLinear);
    ((void (*)(id, SEL, NSInteger))objc_msgSend)(curveGeom, sel_registerName("setCurveEndCaps:"), MTLCurveEndCapsSphere);

    MTL4PrimitiveAccelerationStructureDescriptor *primDesc = [MTL4PrimitiveAccelerationStructureDescriptor new];
    primDesc.geometryDescriptors = @[curveGeom];
    primDesc.motionKeyframeCount = 2;
    primDesc.motionStartTime = 0.0f;
    primDesc.motionEndTime = 1.0f;

    MTLAccelerationStructureSizes blasSizes = [ctx->device accelerationStructureSizesWithDescriptor:primDesc];
    require_ok(blasSizes.accelerationStructureSize > 0 && blasSizes.buildScratchBufferSize > 0,
               "motion curve BLAS sizes returned zero");
    id<MTLAccelerationStructure> curveBlas = [ctx->device newAccelerationStructureWithDescriptor:primDesc];
    id<MTLBuffer> blasScratch = [ctx->device newBufferWithLength:blasSizes.buildScratchBufferSize options:MTLResourceStorageModePrivate];
    id<MTL4CommandBuffer> cmd = [ctx->device newCommandBuffer];
    require_ok(curveBlas && blasScratch && cmd, "motion curve BLAS allocation failed");

    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc buildAccelerationStructure:curveBlas descriptor:primDesc
                      scratchBuffer:(MTL4BufferRange){blasScratch.gpuAddress, blasScratch.length}];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);

    // Indirect motion TLAS with over-limit GPU counts (5 > max 1, 9 > max 2) to verify count clamping.
    const MTLIndirectAccelerationStructureMotionInstanceDescriptor inst = {
        .mask = 0xff,
        .accelerationStructureID = curveBlas.gpuResourceID,
        .motionTransformsCount = 2,
        .motionEndTime = 1.0f,
    };
    const float transforms[24] = {
        1, 0, 0,  0, 1, 0,  0, 0, 1,  0, 0, 0,
        1, 0, 0,  0, 1, 0,  0, 0, 1,  1, 0, 0,
    };
    const uint32_t overInstCount = 5u;
    const uint32_t overXformCount = 9u;
    id<MTLBuffer> instBuf = [ctx->device newBufferWithBytes:&inst length:sizeof(inst) options:MTLResourceStorageModeShared];
    id<MTLBuffer> xformBuf = [ctx->device newBufferWithBytes:transforms length:sizeof(transforms) options:MTLResourceStorageModeShared];
    id<MTLBuffer> instCountBuf = [ctx->device newBufferWithBytes:&overInstCount length:sizeof(overInstCount) options:MTLResourceStorageModeShared];
    id<MTLBuffer> xformCountBuf = [ctx->device newBufferWithBytes:&overXformCount length:sizeof(overXformCount) options:MTLResourceStorageModeShared];
    require_ok(instBuf && xformBuf && instCountBuf && xformCountBuf, "indirect motion TLAS buffer setup failed");

    MTL4IndirectInstanceAccelerationStructureDescriptor *tlasDesc = [MTL4IndirectInstanceAccelerationStructureDescriptor new];
    tlasDesc.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeIndirectMotion;
    tlasDesc.maxInstanceCount = 1;
    tlasDesc.maxMotionTransformCount = 2;
    tlasDesc.instanceDescriptorBuffer = (MTL4BufferRange){instBuf.gpuAddress, instBuf.length};
    tlasDesc.instanceCountBuffer = (MTL4BufferRange){instCountBuf.gpuAddress, instCountBuf.length};
    tlasDesc.motionTransformBuffer = (MTL4BufferRange){xformBuf.gpuAddress, xformBuf.length};
    tlasDesc.motionTransformCountBuffer = (MTL4BufferRange){xformCountBuf.gpuAddress, xformCountBuf.length};

    MTLAccelerationStructureSizes tlasSizes = [ctx->device accelerationStructureSizesWithDescriptor:tlasDesc];
    require_ok(tlasSizes.accelerationStructureSize > 0 && tlasSizes.buildScratchBufferSize > 0,
               "indirect motion TLAS sizes returned zero");
    id<MTLAccelerationStructure> tlas = [ctx->device newAccelerationStructureWithDescriptor:tlasDesc];
    id<MTLBuffer> tlasScratch = [ctx->device newBufferWithLength:tlasSizes.buildScratchBufferSize options:MTLResourceStorageModePrivate];
    require_ok(tlas && tlasScratch, "indirect motion TLAS allocation failed");

    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    enc = [cmd computeCommandEncoder];
    [enc buildAccelerationStructure:tlas descriptor:tlasDesc
                      scratchBuffer:(MTL4BufferRange){tlasScratch.gpuAddress, tlasScratch.length}];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);

    // Zero-instance indirect motion TLAS build must also succeed cleanly.
    const uint32_t zeroCount = 0u;
    memcpy(instCountBuf.contents, &zeroCount, sizeof(zeroCount));
    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    enc = [cmd computeCommandEncoder];
    [enc buildAccelerationStructure:tlas descriptor:tlasDesc
                      scratchBuffer:(MTL4BufferRange){tlasScratch.gpuAddress, tlasScratch.length}];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);

    puts("METAL4_CERT_PASS motion_curve_and_indirect_motion_tlas");
}

// -----------------------------------------------------------------------------
// 6. Int4 / UInt4 MTLTensor creation, CPU nibble round-trip, GPU copyFromTensor: + shader read/write
// -----------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
static void test_int4_uint4_tensors(CertCtx *ctx) {
    NSError *err = nil;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
    const MTLTensorDataType dtypes[2] = { MTLTensorDataTypeInt4, MTLTensorDataTypeUInt4 };
#pragma clang diagnostic pop
    const BOOL isSigned[2] = { YES, NO };

    // Compile GPU nibble read/write verification kernel (packed 2 nibbles/byte LE along dim 0).
    MTL4LibraryDescriptor *libDesc = [MTL4LibraryDescriptor new];
    libDesc.source =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct NibbleArgs { uint width; uint height; uint srcByteStride; uint dstByteStride; uint isSigned; };\n"
         "kernel void cert_nibble_rw(const device uchar *src [[buffer(0)]],\n"
         "                           device uchar *dst [[buffer(1)]],\n"
         "                           device int *unpacked [[buffer(2)]],\n"
         "                           constant NibbleArgs &a [[buffer(3)]],\n"
         "                           uint2 gid [[thread_position_in_grid]]) {\n"
         "    if (gid.x * 2u >= a.width || gid.y >= a.height) return;\n"
         "    uchar raw = src[gid.y * a.srcByteStride + gid.x];\n"
         "    uchar lo = raw & 0x0Fu;\n"
         "    uchar hi = (raw >> 4u) & 0x0Fu;\n"
         "    int v0 = a.isSigned ? ((int)(char)(lo << 4u) >> 4) : (int)lo;\n"
         "    int v1 = a.isSigned ? ((int)(char)(hi << 4u) >> 4) : (int)hi;\n"
         "    unpacked[gid.y * a.width + gid.x * 2u] = v0;\n"
         "    unpacked[gid.y * a.width + gid.x * 2u + 1u] = v1;\n"
         "    uchar w0 = (lo + 1u) & 0x0Fu;\n"
         "    uchar w1 = (hi + 1u) & 0x0Fu;\n"
         "    dst[gid.y * a.dstByteStride + gid.x] = (uchar)(w0 | (w1 << 4u));\n"
         "}\n";
    id<MTLLibrary> lib = [ctx->compiler newLibraryWithDescriptor:libDesc error:&err];
    require_ok(lib != nil, "nibble shader MSL compile failed");
    MTL4LibraryFunctionDescriptor *fnDesc = [MTL4LibraryFunctionDescriptor new];
    fnDesc.library = lib; fnDesc.name = @"cert_nibble_rw";
    MTL4ComputePipelineDescriptor *cpDesc = [MTL4ComputePipelineDescriptor new];
    cpDesc.computeFunctionDescriptor = fnDesc;
    id<MTLComputePipelineState> nibPso =
        [ctx->compiler newComputePipelineStateWithDescriptor:cpDesc compilerTaskOptions:nil error:&err];
    require_ok(nibPso != nil, "nibble compute PSO failed");

    MTL4ArgumentTableDescriptor *atDesc = [MTL4ArgumentTableDescriptor new];
    atDesc.maxBufferBindCount = 4;
    id<MTL4ArgumentTable> table = [ctx->device newArgumentTableWithDescriptor:atDesc error:&err];
    id<MTL4CommandBuffer> cmd = [ctx->device newCommandBuffer];
    require_ok(table && cmd, "tensor cert command/table setup failed");

    for (int t = 0; t < 2; ++t) {
        const NSInteger shape[] = { 32, 4 };
        const NSInteger stridedSteps[] = { 1, 256 }; // 128-byte row stride

        // Fail-closed alignment/bounds rejections on Garnet.
        if (!ctx->reference) {
            MTLTensorDescriptor *badDesc = [MTLTensorDescriptor new];
            badDesc.usage = MTLTensorUsageCompute;
            badDesc.dataType = dtypes[t];
            const NSInteger oddDim0[] = { 7, 4 };
            badDesc.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:oddDim0];
            require_ok([ctx->device tensorSizeAndAlignWithDescriptor:badDesc].size == 0,
                       "odd dim0 Int4/UInt4 descriptor was not rejected");
            err = nil;
            require_ok([ctx->device newTensorWithDescriptor:badDesc error:&err] == nil && err != nil,
                       "odd dim0 Int4/UInt4 standalone tensor was not rejected");

            badDesc.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shape];
            const NSInteger oddStride1[] = { 1, 33 };
            badDesc.strides = [[MTLTensorExtents alloc] initWithRank:2 values:oddStride1];
            id<MTLBuffer> tmpBuf = [ctx->device newBufferWithLength:512 options:MTLResourceStorageModeShared];
            err = nil;
            require_ok([tmpBuf newTensorWithDescriptor:badDesc offset:0 error:&err] == nil && err != nil,
                       "odd stride1 Int4/UInt4 buffer view was not rejected");
        }

        // Packed standalone tensor {32, 4} (64 bytes) & strided buffer view {32, 4} with stride {1, 256} (400 bytes).
        MTLTensorDescriptor *packDesc = [MTLTensorDescriptor new];
        packDesc.usage = MTLTensorUsageCompute;
        packDesc.dataType = dtypes[t];
        packDesc.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shape];
        MTLSizeAndAlign packSA = [ctx->device tensorSizeAndAlignWithDescriptor:packDesc];
        require_ok(packSA.size >= 64 && packSA.align >= 1, "packed Int4/UInt4 tensorSizeAndAlign invalid");

        id<MTLTensor> standalone = [ctx->device newTensorWithDescriptor:packDesc error:&err];
        require_ok(standalone && !standalone.buffer && standalone.gpuResourceID._impl,
                   "standalone Int4/UInt4 tensor creation failed");

        MTLTensorDescriptor *viewDesc = [MTLTensorDescriptor new];
        viewDesc.usage = MTLTensorUsageCompute;
        viewDesc.dataType = dtypes[t];
        viewDesc.dimensions = [[MTLTensorExtents alloc] initWithRank:2 values:shape];
        viewDesc.strides = [[MTLTensorExtents alloc] initWithRank:2 values:stridedSteps];

        id<MTLBuffer> srcBuf = [ctx->device newBufferWithLength:512 options:MTLResourceStorageModeShared];
        id<MTLBuffer> dstBuf = [ctx->device newBufferWithLength:512 options:MTLResourceStorageModeShared];
        id<MTLBuffer> gpuDstBuf = [ctx->device newBufferWithLength:512 options:MTLResourceStorageModeShared];
        id<MTLBuffer> unpackBuf = [ctx->device newBufferWithLength:128 * sizeof(int32_t) options:MTLResourceStorageModeShared];
        require_ok(srcBuf && dstBuf && gpuDstBuf && unpackBuf, "Int4/UInt4 backing buffers failed");
        memset(srcBuf.contents, 0, 512);
        memset(dstBuf.contents, 0, 512);
        memset(gpuDstBuf.contents, 0, 512);

        id<MTLTensor> srcTensor = [srcBuf newTensorWithDescriptor:viewDesc offset:0 error:&err];
        id<MTLTensor> dstTensor = [dstBuf newTensorWithDescriptor:packDesc offset:0 error:&err];
        id<MTLTensor> gpuDstTensor = [gpuDstBuf newTensorWithDescriptor:viewDesc offset:0 error:&err];
        require_ok(srcTensor && dstTensor && gpuDstTensor, "Int4/UInt4 buffer-backed tensor view creation failed");

        // CPU nibble upload & readback via replaceSliceOrigin: / getBytes:.
        uint8_t hostIn[64];
        for (size_t i = 0; i < 64; ++i) {
            uint8_t lo = (uint8_t)((i * 3u) & 0x0Fu);
            uint8_t hi = (uint8_t)((i * 3u + 1u) & 0x0Fu);
            hostIn[i] = (uint8_t)(lo | (hi << 4u));
        }
        const NSInteger zero2[] = { 0, 0 };
        const NSInteger hostSteps[] = { 1, 32 };
        MTLTensorExtents *eZero = [[MTLTensorExtents alloc] initWithRank:2 values:zero2];
        MTLTensorExtents *eShape = [[MTLTensorExtents alloc] initWithRank:2 values:shape];
        MTLTensorExtents *eHost = [[MTLTensorExtents alloc] initWithRank:2 values:hostSteps];
        [srcTensor replaceSliceOrigin:eZero sliceDimensions:eShape withBytes:hostIn strides:eHost];

        uint8_t hostOut[64] = {0};
        [srcTensor getBytes:hostOut strides:eHost fromSliceOrigin:eZero sliceDimensions:eShape];
        require_ok(memcmp(hostIn, hostOut, sizeof(hostIn)) == 0, "Int4/UInt4 CPU nibble slice round-trip mismatch");

        if (!ctx->reference) {
            const NSInteger oddOrig[] = { 1, 0 };
            const NSInteger subExt[] = { 4, 2 };
            MTLTensorExtents *eOdd = [[MTLTensorExtents alloc] initWithRank:2 values:oddOrig];
            MTLTensorExtents *eSub = [[MTLTensorExtents alloc] initWithRank:2 values:subExt];
            BOOL oddRejected = NO;
            @try { [srcTensor getBytes:hostOut strides:eHost fromSliceOrigin:eOdd sliceDimensions:eSub]; }
            @catch (NSException *ex) { oddRejected = [ex.name isEqualToString:NSInvalidArgumentException]; }
            require_ok(oddRejected, "odd dim0 CPU slice origin was not rejected");
        }

        // GPU copyFromTensor: strided srcTensor -> packed dstTensor, verify exact packed nibbles.
        [cmd beginCommandBufferWithAllocator:ctx->allocator];
        id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        [enc copyFromTensor:srcTensor sourceOrigin:eZero sourceDimensions:eShape
                   toTensor:dstTensor destinationOrigin:eZero destinationDimensions:eShape];
        [enc endEncoding];
        [cmd endCommandBuffer];
        cert_commit_and_wait(ctx, &cmd, 1);
        require_ok(memcmp(dstBuf.contents, hostIn, sizeof(hostIn)) == 0,
                   "GPU copyFromTensor: Int4/UInt4 strided->packed mismatch");

        // GPU shader read/write verification + copyFromTensor: gpuDstTensor -> standalone -> CPU getBytes:.
        typedef struct { uint32_t width, height, srcByteStride, dstByteStride, isSigned; } NibbleArgs;
        const NibbleArgs nargs = { 32u, 4u, 128u, 128u, isSigned[t] ? 1u : 0u };
        id<MTLBuffer> argBuf = [ctx->device newBufferWithBytes:&nargs length:sizeof(nargs) options:MTLResourceStorageModeShared];
        require_ok(argBuf != nil, "nibble shader arg buffer failed");

        [table setAddress:srcBuf.gpuAddress atIndex:0];
        [table setAddress:gpuDstBuf.gpuAddress atIndex:1];
        [table setAddress:unpackBuf.gpuAddress atIndex:2];
        [table setAddress:argBuf.gpuAddress atIndex:3];

        [cmd beginCommandBufferWithAllocator:ctx->allocator];
        enc = [cmd computeCommandEncoder];
        [enc setComputePipelineState:nibPso];
        [enc setArgumentTable:table];
        [enc dispatchThreads:MTLSizeMake(16, 4, 1) threadsPerThreadgroup:MTLSizeMake(16, 4, 1)];
        [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
        [enc copyFromTensor:gpuDstTensor sourceOrigin:eZero sourceDimensions:eShape
                   toTensor:standalone destinationOrigin:eZero destinationDimensions:eShape];
        [enc endEncoding];
        [cmd endCommandBuffer];
        cert_commit_and_wait(ctx, &cmd, 1);

        const int32_t *unpacked = unpackBuf.contents;
        for (size_t i = 0; i < 64; ++i) {
            const uint8_t lo = hostIn[i] & 0x0Fu;
            const uint8_t hi = (hostIn[i] >> 4u) & 0x0Fu;
            const int32_t expect0 = isSigned[t] ? ((lo & 0x08u) ? (int32_t)lo - 16 : (int32_t)lo) : (int32_t)lo;
            const int32_t expect1 = isSigned[t] ? ((hi & 0x08u) ? (int32_t)hi - 16 : (int32_t)hi) : (int32_t)hi;
            require_ok(unpacked[i * 2u] == expect0 && unpacked[i * 2u + 1u] == expect1,
                       "GPU shader Int4/UInt4 nibble unpack mismatch");
        }
        memset(hostOut, 0, sizeof(hostOut));
        [standalone getBytes:hostOut strides:eHost fromSliceOrigin:eZero sliceDimensions:eShape];
        for (size_t i = 0; i < 64; ++i) {
            const uint8_t w0 = ((hostIn[i] & 0x0Fu) + 1u) & 0x0Fu;
            const uint8_t w1 = (((hostIn[i] >> 4u) & 0x0Fu) + 1u) & 0x0Fu;
            require_ok(hostOut[i] == (uint8_t)(w0 | (w1 << 4u)),
                       "GPU shader write -> copyFromTensor -> CPU getBytes nibble mismatch");
        }
    }

    puts("METAL4_CERT_PASS int4_uint4_tensors");
}

API_AVAILABLE(macos(26.0))
static MTLTensorExtents *extent2(NSInteger x, NSInteger y) {
    const NSInteger dims[] = {x, y};
    return [[MTLTensorExtents alloc] initWithRank:2 values:dims];
}

API_AVAILABLE(macos(26.0))
static void test_command_bindings(CertCtx *ctx) {
    NSError *err = nil;
    MTL4LibraryDescriptor *libDesc = [MTL4LibraryDescriptor new];
    libDesc.source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void write_index(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) { out[i] = i + 17; }";
    MTL4LibraryFunctionDescriptor *fn = [MTL4LibraryFunctionDescriptor new];
    fn.library = [ctx->compiler newLibraryWithDescriptor:libDesc error:&err];
    fn.name = @"write_index";
    MTL4ComputePipelineDescriptor *pd = [MTL4ComputePipelineDescriptor new];
    pd.computeFunctionDescriptor = fn;
    id<MTLComputePipelineState> pso = [ctx->compiler newComputePipelineStateWithDescriptor:pd
                                                                   compilerTaskOptions:nil error:&err];
    require_ok(pso != nil, "command pipeline creation failed");
    MTL4CounterHeapDescriptor *hd = [MTL4CounterHeapDescriptor new];
    hd.type = MTL4CounterHeapTypeTimestamp;
    hd.count = 2;
    id<MTL4CounterHeap> counters = [ctx->device newCounterHeapWithDescriptor:hd error:&err];
    MTL4ArgumentTableDescriptor *ad = [MTL4ArgumentTableDescriptor new];
    ad.maxBufferBindCount = 1;
    id<MTL4ArgumentTable> table = [ctx->device newArgumentTableWithDescriptor:ad error:&err];
    id<MTL4CommandBuffer> cmd = [ctx->device newCommandBuffer];
    require_ok(table && counters && cmd, "command resources unavailable");
    id<MTLBuffer> a = [ctx->device newBufferWithLength:512 options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [ctx->device newBufferWithLength:512 options:MTLResourceStorageModeShared];
    require_ok(a && b, "command buffers unavailable");
    memset(a.contents, 0xa5, a.length);
    memset(b.contents, 0x5a, b.length);
    MTLTensorDescriptor *td = [MTLTensorDescriptor new];
    td.dataType = MTLTensorDataTypeUInt32;
    td.usage = MTLTensorUsageCompute;
    td.dimensions = extent2(12, 4);
    td.strides = extent2(1, 16);
    id<MTLTensor> src = [a newTensorWithDescriptor:td offset:32 error:&err];
    td.strides = extent2(1, 20);
    id<MTLTensor> dst = [b newTensorWithDescriptor:td offset:64 error:&err];
    require_ok(src && dst, "strided command tensor creation failed");
    [table setResource:src.gpuResourceID atBufferIndex:0];
    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc writeTimestampWithGranularity:MTL4TimestampGranularityPrecise intoHeap:counters atIndex:0];
    [enc setComputePipelineState:pso];
    [enc setArgumentTable:table];
    [enc dispatchThreads:MTLSizeMake(39, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [enc barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageBlit visibilityOptions:MTL4VisibilityOptionDevice];
    [enc endEncoding];
    enc = [cmd computeCommandEncoder];
    require_ok([enc respondsToSelector:@selector(copyFromTensor:sourceOrigin:sourceDimensions:toTensor:destinationOrigin:destinationDimensions:)],
               "copyFromTensor unavailable");
    [enc copyFromTensor:src sourceOrigin:extent2(2, 1) sourceDimensions:extent2(5, 2)
               toTensor:dst destinationOrigin:extent2(3, 2) destinationDimensions:extent2(5, 2)];
    [enc writeTimestampWithGranularity:MTL4TimestampGranularityPrecise intoHeap:counters atIndex:1];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);
    for (unsigned i = 0; i < 128; ++i)
        require_ok(((uint32_t *)a.contents)[i] == (i >= 8 && i < 47 ? i - 8 + 17 : 0xa5a5a5a5u),
                   "dispatchThreads wrote outside the requested grid or missed a thread");
    for (unsigned i = 0; i < 128; ++i) {
        uint32_t expected = 0x5a5a5a5au;
        for (unsigned row = 0; row < 2; ++row) {
            unsigned start = 16 + (2 + row) * 20 + 3;
            if (i >= start && i < start + 5) expected = 17 + (1 + row) * 16 + 2 + i - start;
        }
        require_ok(((uint32_t *)b.contents)[i] == expected, "strided tensor copy or guard mismatch");
    }
    NSData *samples = [counters resolveCounterRange:NSMakeRange(0, 2)];
    const uint64_t *times = samples.bytes;
    require_ok(samples.length == 16 && times[0] && times[1] > times[0], "timestamps out of order");
    [ctx->queue waitForEvent:ctx->event value:ctx->eventValue];
    require_ok(![counters resolveCounterRange:NSMakeRange(1, 2)], "counter overrun accepted");

    [table setAddress:a.gpuAddress + 320 atIndex:0];
    [cmd beginCommandBufferWithAllocator:ctx->allocator];
    enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setArgumentTable:table];
    [enc dispatchThreads:MTLSizeMake(39, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
    [enc endEncoding];
    [cmd endCommandBuffer];
    cert_commit_and_wait(ctx, &cmd, 1);
    for (unsigned i = 0; i < 128; ++i) {
        uint32_t expected = i >= 8 && i < 47 ? i - 8 + 17 : 0xa5a5a5a5u;
        if (i >= 80 && i < 119) expected = i - 80 + 17;
        require_ok(((uint32_t *)a.contents)[i] == expected, "address offset or guard mismatch");
    }

    // Check rejection through commit feedback, including stale or unowned addresses.
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> alias = [ctx->device newBufferWithLength:512 options:0];
    require_ok(alias != nil, "alias buffer unavailable");
    for (unsigned bad = 0; bad < 8; ++bad) {
        [cmd beginCommandBufferWithAllocator:ctx->allocator];
        enc = [cmd computeCommandEncoder];
        if (bad >= 3) {
            if (bad == 3) [table setAddress:a.gpuAddress + a.length atIndex:0];
            if (bad == 4) [table setAddress:UINT64_MAX atIndex:0];
            if (bad == 5) {
                @autoreleasepool {
                    id<MTLBuffer> tmp = [ctx->device newBufferWithLength:512 options:0];
                    require_ok(tmp != nil, "temporary buffer unavailable");
                    [table setAddress:tmp.gpuAddress atIndex:0];
                }
            }
            if (bad == 6) {
                [table setAddress:a.gpuAddress atIndex:0];
                MTLResourceID invalid = {a.gpuAddress};
                [table setResource:invalid atBufferIndex:0];
            }
            if (bad == 7) {
                [table setAddress:alias.gpuAddress atIndex:0];
                [alias makeAliasable];
            }
            [enc setComputePipelineState:pso];
            [enc setArgumentTable:table];
            [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        } else if (bad == 2) {
            [enc writeTimestampWithGranularity:MTL4TimestampGranularityPrecise intoHeap:counters atIndex:2];
        } else {
            [enc copyFromTensor:src sourceOrigin:extent2(0, 0) sourceDimensions:extent2(5, 1)
                       toTensor:bad ? dst : src destinationOrigin:extent2(bad ? 8 : 1, 0)
          destinationDimensions:extent2(5, 1)];
        }
        [enc endEncoding];
        [cmd endCommandBuffer];
        MTL4CommitOptions *opts = [MTL4CommitOptions new];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block NSError *rejected = nil;
        [opts addFeedbackHandler:^(id<MTL4CommitFeedback> result) {
            rejected = result.error;
            dispatch_semaphore_signal(done);
        }];
        [ctx->queue commit:&cmd count:1 options:opts];
        require_ok(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0 &&
                   rejected != nil, "invalid command did not report an error");
        [ctx->allocator reset];
    }
    id<MTLEvent> localEvent = [ctx->device newEvent];
    require_ok(localEvent != nil, "local event unavailable");
    [ctx->queue signalEvent:localEvent value:1];
    [ctx->queue waitForEvent:localEvent value:1];

    // Each row packs two 4-bit elements per byte. Only the middle eight bytes move.
    td.dimensions = extent2(32, 3);
    for (unsigned sign = 0; sign < 2; ++sign) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
        td.dataType = sign ? MTLTensorDataTypeInt4 : MTLTensorDataTypeUInt4;
#pragma clang diagnostic pop
        td.strides = extent2(1, 64);
        src = [a newTensorWithDescriptor:td offset:32 error:&err];
        td.strides = nil;
        dst = [b newTensorWithDescriptor:td offset:64 error:&err];
        require_ok(src && dst, "packed tensor view creation failed");
        uint8_t *input = a.contents;
        for (unsigned i = 0; i < 512; ++i) input[i] = (uint8_t)(i * 37 + sign);
        memset(b.contents, 0x5a, b.length);
        [cmd beginCommandBufferWithAllocator:ctx->allocator];
        enc = [cmd computeCommandEncoder];
        [enc copyFromTensor:src sourceOrigin:extent2(4, 0) sourceDimensions:extent2(16, 3)
                   toTensor:dst destinationOrigin:extent2(8, 0) destinationDimensions:extent2(16, 3)];
        [enc endEncoding];
        [cmd endCommandBuffer];
        cert_commit_and_wait(ctx, &cmd, 1);
        for (unsigned i = 0; i < 512; ++i) {
            unsigned row = (i - 64) / 16, col = i % 16;
            uint8_t expected = row < 3 && col >= 4 && col < 12 ? input[32 + row * 32 + col - 2] : 0x5a;
            require_ok(((uint8_t *)b.contents)[i] == expected, "packed copy or padding mismatch");
        }
    }
    puts("METAL4_CERT_PASS command_bindings");
}

// -----------------------------------------------------------------------------
// Managed buffers: CPU writes reach a Metal 4 dispatch
// -----------------------------------------------------------------------------
API_AVAILABLE(macos(26.0))
static void test_managed_upload(CertCtx *ctx) {
    NSError *err = nil;
    MTL4LibraryDescriptor *libDesc = [MTL4LibraryDescriptor new];
    libDesc.source =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "kernel void cert_managed_copy(const device uint *src [[buffer(0)]], device uint *dst [[buffer(1)]],\n"
         "                              uint i [[thread_position_in_grid]]) { dst[i] = src[i]; }\n";
    id<MTLLibrary> lib = [ctx->compiler newLibraryWithDescriptor:libDesc error:&err];
    require_ok(lib != nil, "managed copy MSL compile failed");
    MTL4LibraryFunctionDescriptor *fnDesc = [MTL4LibraryFunctionDescriptor new];
    fnDesc.library = lib; fnDesc.name = @"cert_managed_copy";
    MTL4ComputePipelineDescriptor *cpDesc = [MTL4ComputePipelineDescriptor new];
    cpDesc.computeFunctionDescriptor = fnDesc;
    id<MTLComputePipelineState> pso =
        [ctx->compiler newComputePipelineStateWithDescriptor:cpDesc compilerTaskOptions:nil error:&err];
    require_ok(pso != nil, "managed copy PSO failed");

    const NSUInteger words = (1u << 20) / sizeof(uint32_t);
    id<MTLBuffer> src = [ctx->device newBufferWithLength:1u << 20 options:MTLResourceStorageModeManaged];
    id<MTLBuffer> dst = [ctx->device newBufferWithLength:1u << 20 options:MTLResourceStorageModeShared];
    MTL4ArgumentTableDescriptor *atDesc = [MTL4ArgumentTableDescriptor new];
    atDesc.maxBufferBindCount = 2;
    id<MTL4ArgumentTable> table = [ctx->device newArgumentTableWithDescriptor:atDesc error:&err];
    id<MTL4CommandBuffer> cmd = [ctx->device newCommandBuffer];
    id<MTLResidencySet> residency =
        [ctx->device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&err];
    require_ok(src && dst && table && cmd && residency, "managed copy setup failed");
    [residency addAllocation:src];
    [residency addAllocation:dst];
    [residency commit];
    [ctx->queue addResidencySet:residency];
    [table setAddress:src.gpuAddress atIndex:0];
    [table setAddress:dst.gpuAddress atIndex:1];

    for (uint32_t round = 1u; round <= 2u; ++round) {
        uint32_t *in = src.contents;
        for (NSUInteger i = 0; i < words; ++i) in[i] = (uint32_t)i * 2654435761u + round;
        [src didModifyRange:NSMakeRange(0, src.length)];
        memset(dst.contents, 0, dst.length);

        [cmd beginCommandBufferWithAllocator:ctx->allocator];
        id<MTL4ComputeCommandEncoder> enc = [cmd computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setArgumentTable:table];
        [enc dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cmd endCommandBuffer];
        cert_commit_and_wait(ctx, &cmd, 1);

        const uint32_t *out = dst.contents;
        for (NSUInteger i = 0; i < words; ++i)
            require_ok(out[i] == (uint32_t)i * 2654435761u + round, "Managed CPU write did not reach the GPU");
    }
    [ctx->queue removeResidencySet:residency];
    puts("METAL4_CERT_PASS managed_upload");
}

int main(int argc, const char **argv) {
    if (@available(macOS 26.0, *)) {
        @autoreleasepool {
            setvbuf(stdout, NULL, _IONBF, 0);
            const BOOL commandsOnly = argc == 3 && strcmp(argv[2], "--commands-only") == 0;
            if (argc > 2 && !commandsOnly) {
                fprintf(stderr, "Usage: %s [/path/to/GarnetMetal.bundle|--reference|--system] [--commands-only]\n", argv[0]);
                return 2;
            }
            const BOOL reference = (argc >= 2 && strcmp(argv[1], "--reference") == 0);
            const BOOL useSystem = (argc == 1 || strcmp(argv[1], "--system") == 0);
            if (commandsOnly && (reference || useSystem)) return 2;
            setenv("GARNET_METAL4", "1", 1);
            if (geteuid() == 0 && (getenv("GARNET_ALLOW") || getenv("RDNA4M_ALLOW")))
                setenv("GARNET_TEST_INPROC", "1", 0);

            id<MTLDevice> device = nil;
            if (reference || useSystem) {
                device = MTLCreateSystemDefaultDevice();
            } else {
                NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
                NSError *loadErr = nil;
                require_ok(bundle && [bundle loadAndReturnError:&loadErr], "failed to load GarnetMetal.bundle");
                Class cls = [bundle classNamed:@"GarnetDevice"];
                require_ok(cls != Nil, "GarnetDevice class missing");
                device = create_garnet_device(cls);
            }
            require_ok(device != nil, "failed to acquire MTLDevice");
            printf("METAL4_CERT_DEVICE name=%s metal4=%d apple1=%d\n",
                   device.name.UTF8String ?: "?",
                   [device supportsFamily:MTLGPUFamilyMetal4] ? 1 : 0,
                   [device supportsFamily:MTLGPUFamilyApple1] ? 1 : 0);
            require_ok([device supportsFamily:MTLGPUFamilyMetal4], "device lacks MTLGPUFamilyMetal4");
            if (!reference)
                require_ok(![device supportsFamily:MTLGPUFamilyApple1], "discrete Garnet device must not advertise Apple1");

            NSError *err = nil;
            id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&err];
            id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
            id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
            id<MTLSharedEvent> event = [device newSharedEvent];
            require_ok(compiler && queue && allocator && event, "Metal 4 core object creation failed");

            CertCtx ctx = {
                .device = device,
                .compiler = compiler,
                .queue = queue,
                .allocator = allocator,
                .event = event,
                .eventValue = 0u,
                .reference = reference,
            };

            if (commandsOnly) {
                test_command_bindings(&ctx);
                return 0;
            }
            test_placement_sparse(&ctx);
            test_suspending_resuming_render(&ctx);
            test_archive_and_serializer(&ctx);
            test_compiler_linking_stitching_specialization(&ctx);
            test_motion_curve_and_indirect_motion_tlas(&ctx);
            test_int4_uint4_tensors(&ctx);
            test_managed_upload(&ctx);

            puts("METAL4_CERT_ALL_PASS");
            return 0;
        }
    }
    fprintf(stderr, "METAL4_CERT_SKIP requires macOS 26\n");
    return 77;
}
