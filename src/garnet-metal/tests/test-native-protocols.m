// SPDX-License-Identifier: MIT
// Protocol conformance, resource properties and blit paths of the native backend.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

/* Resource completion is MTLResource SPI. */
@protocol GmResourceCompletion
- (BOOL)isComplete;
- (void)waitUntilComplete;
@end
@interface NSObject (GmDeviceFactory)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; NSLog(@"FAIL line %d: %@", __LINE__, \
    [NSString stringWithFormat:__VA_ARGS__]); } } while (0)

static BOOL run_cb(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) NSLog(@"command buffer error %@", cb.error);
    return cb.status == MTLCommandBufferStatusCompleted;
}

static id<MTLTexture> make_texture(id<MTLDevice> device, MTLPixelFormat format, MTLTextureType type,
                                   NSUInteger w, NSUInteger h, NSUInteger d, NSUInteger layers, NSUInteger levels) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = type;
    td.pixelFormat = format;
    td.width = w;
    td.height = h;
    td.depth = d;
    td.arrayLength = type == MTLTextureType2DArray ? layers : 1;
    td.mipmapLevelCount = levels;
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead;
    return [device newTextureWithDescriptor:td];
}

static void upload(id<MTLBlitCommandEncoder> blit, id<MTLBuffer> buf, id<MTLTexture> tex, NSUInteger slice,
                   NSUInteger level, NSUInteger bpp) {
    const NSUInteger w = MAX(tex.width >> level, 1u), h = MAX(tex.height >> level, 1u),
                     d = MAX(tex.depth >> level, 1u);
    [blit copyFromBuffer:buf sourceOffset:0 sourceBytesPerRow:w * bpp sourceBytesPerImage:w * h * bpp
              sourceSize:MTLSizeMake(w, h, d) toTexture:tex destinationSlice:slice destinationLevel:level
       destinationOrigin:MTLOriginMake(0, 0, 0)];
}

static id<MTLBuffer> download(id<MTLDevice> device, id<MTLBlitCommandEncoder> blit, id<MTLTexture> tex,
                              NSUInteger slice, NSUInteger level, NSUInteger bpp) {
    const NSUInteger w = MAX(tex.width >> level, 1u), h = MAX(tex.height >> level, 1u),
                     d = MAX(tex.depth >> level, 1u);
    id<MTLBuffer> buf = [device newBufferWithLength:w * h * d * bpp options:MTLResourceStorageModeShared];
    memset(buf.contents, 0xcd, buf.length);
    [blit copyFromTexture:tex sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(w, h, d) toBuffer:buf destinationOffset:0
   destinationBytesPerRow:w * bpp destinationBytesPerImage:w * h * bpp];
    return buf;
}

/* Level 0 holds 4x4(x4) constant blocks, so the first two generated levels are exact. */
static void mipmaps(id<MTLDevice> device, id<MTLCommandQueue> queue, MTLPixelFormat format,
                    MTLTextureType type) {
    const NSUInteger depth = type == MTLTextureType3D ? 8 : 1;
    const NSUInteger slices = type == MTLTextureType2DArray ? 3 : type == MTLTextureTypeCube ? 6 : 1;
    id<MTLTexture> tex = make_texture(device, format, type, 8, 8, depth, slices, 4);
    CHECK(tex, @"texture %lu/%lu", (unsigned long)format, (unsigned long)type);
    if (!tex) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (NSUInteger s = 0; s < slices; ++s) {
        id<MTLBuffer> src = [device newBufferWithLength:8 * 8 * depth * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = src.contents;
        for (NSUInteger z = 0; z < depth; ++z)
            for (NSUInteger y = 0; y < 8; ++y)
                for (NSUInteger x = 0; x < 8; ++x, p += 4) {
                    p[0] = (uint8_t)(20 + s * 30); p[1] = x < 4 ? 40 : 200; p[2] = y < 4 ? 60 : 180;
                    p[3] = 255;
                }
        upload(blit, src, tex, s, 0, 4);
    }
    [blit generateMipmapsForTexture:tex];
    NSMutableArray *out = [NSMutableArray array];
    for (NSUInteger s = 0; s < slices; ++s)
        [out addObject:download(device, blit, tex, s, 2, 4)];
    [blit endEncoding];
    CHECK(run_cb(cb), @"mipmap %lu/%lu", (unsigned long)format, (unsigned long)type);
    for (NSUInteger s = 0; s < slices; ++s) {
        const uint8_t *p = [out[s] contents];
        const NSUInteger d = MAX(depth >> 2, 1u);
        for (NSUInteger i = 0; i < 4 * d; ++i) {
            const int expect[4] = {(int)(20 + s * 30), (i & 1) ? 200 : 40, (i & 2) ? 180 : 60, 255};
            for (int c = 0; c < 4; ++c)
                CHECK(abs((int)p[i * 4 + c] - expect[c]) <= 1, @"mip fmt %lu type %lu slice %lu texel %lu ch %d: %d != %d",
                      (unsigned long)format, (unsigned long)type, (unsigned long)s, (unsigned long)i, c,
                      p[i * 4 + c], expect[c]);
        }
    }
}

static void texture_copies(id<MTLDevice> device, id<MTLCommandQueue> queue, MTLPixelFormat format,
                           NSUInteger bpp) {
    id<MTLTexture> a = make_texture(device, format, MTLTextureType2DArray, 16, 8, 1, 2, 3);
    id<MTLTexture> b = make_texture(device, format, MTLTextureType2DArray, 16, 8, 1, 2, 3);
    id<MTLTexture> c = make_texture(device, format, MTLTextureType2DArray, 8, 4, 1, 2, 2);
    CHECK(a && b && c, @"copy textures %lu", (unsigned long)format);
    if (!a || !b || !c) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    NSMutableArray *in = [NSMutableArray array];
    for (NSUInteger s = 0; s < 2; ++s)
        for (NSUInteger l = 0; l < 3; ++l) {
            id<MTLBuffer> src = [device newBufferWithLength:(16 >> l) * (8 >> l) * bpp
                                                    options:MTLResourceStorageModeShared];
            uint8_t *p = src.contents;
            for (NSUInteger i = 0; i < src.length; ++i) p[i] = (uint8_t)(i * 7 + s * 61 + l * 29 + 1) & 0x3f;
            upload(blit, src, a, s, l, bpp);
            [in addObject:src];
        }
    [blit copyFromTexture:a sourceSlice:0 sourceLevel:0 toTexture:b destinationSlice:0 destinationLevel:0
               sliceCount:2 levelCount:3];
    [blit copyFromTexture:a toTexture:c]; /* levels 1 and 2 of a match levels 0 and 1 of c */
    NSMutableArray *outB = [NSMutableArray array], *outC = [NSMutableArray array];
    for (NSUInteger s = 0; s < 2; ++s) {
        for (NSUInteger l = 0; l < 3; ++l) [outB addObject:download(device, blit, b, s, l, bpp)];
        for (NSUInteger l = 0; l < 2; ++l) [outC addObject:download(device, blit, c, s, l, bpp)];
    }
    [blit endEncoding];
    CHECK(run_cb(cb), @"copy %lu", (unsigned long)format);
    for (NSUInteger s = 0; s < 2; ++s) {
        for (NSUInteger l = 0; l < 3; ++l)
            CHECK(!memcmp([outB[s * 3 + l] contents], [in[s * 3 + l] contents], [in[s * 3 + l] length]),
                  @"slice/level copy fmt %lu s %lu l %lu", (unsigned long)format, (unsigned long)s, (unsigned long)l);
        for (NSUInteger l = 0; l < 2; ++l)
            CHECK(!memcmp([outC[s * 2 + l] contents], [in[s * 3 + l + 1] contents], [in[s * 3 + l + 1] length]),
                  @"whole copy fmt %lu s %lu l %lu", (unsigned long)format, (unsigned long)s, (unsigned long)l);
    }
}

/* Shared textures are linear: the CPU placement must be the one the sampler reads. */
static void shared_mips_sampled(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "kernel void fetch(texture2d_array<float> t [[texture(0)]], device float4 *out [[buffer(0)]]) {\n"
         "  uint n = 0;\n"
         "  for (uint s = 0; s < t.get_array_size(); ++s)\n"
         "    for (uint l = 0; l < t.get_num_mip_levels(); ++l)\n"
         "      for (uint y = 0; y < t.get_height(l); ++y)\n"
         "        for (uint x = 0; x < t.get_width(l); ++x) out[n++] = t.read(uint2(x, y), s, l);\n"
         "}\n" options:nil error:&error];
    id<MTLComputePipelineState> pso =
        [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fetch"] error:&error];
    CHECK(pso, @"fetch pipeline %@", error);
    if (!pso) return;
    const NSUInteger sizes[4][4] = {{2, 2, 2, 1}, {16, 8, 5, 1}, {100, 3, 3, 1}, {16, 16, 3, 3}};
    for (int t = 0; t < 4; ++t) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = sizes[t][0];
        td.height = sizes[t][1];
        td.mipmapLevelCount = sizes[t][2];
        td.arrayLength = sizes[t][3];
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [device newTextureWithDescriptor:td];
        NSMutableData *expect = [NSMutableData data];
        for (NSUInteger s = 0; s < td.arrayLength; ++s)
            for (NSUInteger l = 0; l < td.mipmapLevelCount; ++l) {
                const NSUInteger w = MAX(td.width >> l, 1u), h = MAX(td.height >> l, 1u);
                NSMutableData *level = [NSMutableData dataWithLength:w * h * 4];
                uint8_t *p = level.mutableBytes;
                for (NSUInteger i = 0; i < level.length; ++i) p[i] = (uint8_t)(i * 5 + l * 47 + s * 90 + 3);
                [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:l slice:s withBytes:p
                       bytesPerRow:w * 4 bytesPerImage:w * h * 4];
                [expect appendData:level];
            }
        id<MTLBuffer> out = [device newBufferWithLength:expect.length * 4 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setTexture:tex atIndex:0];
        [enc setBuffer:out offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        CHECK(run_cb(cb), @"fetch");
        const float *got = out.contents;
        const uint8_t *want = expect.bytes;
        NSUInteger bad = 0;
        for (NSUInteger i = 0; i < expect.length; ++i) bad += lroundf(got[i] * 255.0f) != want[i];
        CHECK(!bad, @"shared mips %lux%lu levels %lu layers %lu: %lu wrong bytes", (unsigned long)td.width,
              (unsigned long)td.height, (unsigned long)td.mipmapLevelCount, (unsigned long)td.arrayLength,
              (unsigned long)bad);
    }
}

static void counters(id<MTLDevice> device, id<MTLCommandQueue> queue, MTLStorageMode mode) {
    if (![device supportsCounterSampling:MTLCounterSamplingPointAtBlitBoundary]) return;
    MTLCounterSampleBufferDescriptor *sd = [MTLCounterSampleBufferDescriptor new];
    sd.counterSet = device.counterSets.firstObject;
    sd.storageMode = mode;
    sd.sampleCount = 4;
    NSError *error = nil;
    id<MTLCounterSampleBuffer> samples = [device newCounterSampleBufferWithDescriptor:sd error:&error];
    CHECK(samples, @"sample buffer %@", error);
    if (!samples) return;
    id<MTLBuffer> resolved = [device newBufferWithLength:32 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> out = [device newBufferWithLength:32 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit sampleCountersInBuffer:samples atSampleIndex:0 withBarrier:YES];
    [blit sampleCountersInBuffer:samples atSampleIndex:1 withBarrier:YES];
    [blit resolveCounters:samples inRange:NSMakeRange(0, 3) destinationBuffer:resolved destinationOffset:8];
    [blit copyFromBuffer:resolved sourceOffset:8 toBuffer:out destinationOffset:0 size:24];
    [blit endEncoding];
    CHECK(run_cb(cb), @"resolve");
    const uint64_t *t = out.contents;
    CHECK(t[0] && t[0] != ~0ull && t[1] >= t[0] && t[1] != ~0ull && t[2] == ~0ull,
          @"resolved %llu %llu %llu", t[0], t[1], t[2]);
}

static void indirect_commands(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "kernel void mark(device uint *out [[buffer(0)]], constant uint &i [[buffer(1)]]) { out[i] = i + 1; }\n"
        options:nil error:&error];
    MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
    pd.computeFunction = [lib newFunctionWithName:@"mark"];
    pd.supportIndirectCommandBuffers = YES;
    id<MTLComputePipelineState> pso = [device newComputePipelineStateWithDescriptor:pd options:0
                                                                        reflection:nil error:&error];
    MTLIndirectCommandBufferDescriptor *id_ = [MTLIndirectCommandBufferDescriptor new];
    id_.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
    id_.inheritBuffers = NO;
    id_.inheritPipelineState = NO;
    id_.maxKernelBufferBindCount = 2;
    id<MTLIndirectCommandBuffer> a = [device newIndirectCommandBufferWithDescriptor:id_ maxCommandCount:4 options:0];
    id<MTLIndirectCommandBuffer> b = [device newIndirectCommandBufferWithDescriptor:id_ maxCommandCount:4 options:0];
    CHECK(pso && a && b, @"ICB setup %@", error);
    if (!pso || !a || !b) return;
    id<MTLBuffer> out = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLBuffer> index = [device newBufferWithLength:1024 options:MTLResourceStorageModeShared];
    for (uint32_t i = 0; i < 4; ++i) {
        *(uint32_t *)((char *)index.contents + i * 256) = i;
        id<MTLIndirectComputeCommand> c = [a indirectComputeCommandAtIndex:i];
        [c setComputePipelineState:pso];
        [c setKernelBuffer:out offset:0 atIndex:0];
        [c setKernelBuffer:index offset:i * 256 atIndex:1];
        [c concurrentDispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit resetCommandsInBuffer:b withRange:NSMakeRange(0, 4)];
    [blit copyIndirectCommandBuffer:a sourceRange:NSMakeRange(1, 3) destination:b destinationIndex:0];
    [blit resetCommandsInBuffer:b withRange:NSMakeRange(1, 1)];
    [blit optimizeIndirectCommandBuffer:b withRange:NSMakeRange(0, 4)];
    [blit endEncoding];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc useResource:out usage:MTLResourceUsageWrite];
    [enc useResource:index usage:MTLResourceUsageRead];
    [enc executeCommandsInBuffer:b withRange:NSMakeRange(0, 4)];
    [enc endEncoding];
    CHECK(run_cb(cb), @"ICB");
    const uint32_t *v = out.contents;
    CHECK(v[0] == 0 && v[1] == 2 && v[2] == 0 && v[3] == 4, @"ICB results %u %u %u %u", v[0], v[1], v[2], v[3]);
}

static void objects(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    CHECK([device conformsToProtocol:@protocol(MTLDevice)], @"device");
    CHECK([queue conformsToProtocol:@protocol(MTLCommandQueue)], @"queue");
    id<MTLBuffer> buffer = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    CHECK([buffer conformsToProtocol:@protocol(MTLBuffer)] && [buffer conformsToProtocol:@protocol(MTLResource)] &&
          [buffer conformsToProtocol:@protocol(MTLAllocation)], @"buffer protocols");
    id<MTLTexture> tex = make_texture(device, MTLPixelFormatRGBA8Unorm, MTLTextureType2D, 8, 8, 1, 1, 4);
    CHECK([tex conformsToProtocol:@protocol(MTLTexture)] && [tex conformsToProtocol:@protocol(MTLResource)],
          @"texture protocols");
    CHECK(tex.storageMode == MTLStorageModePrivate && tex.heap == nil && tex.allocatedSize >= 8 * 8 * 4,
          @"texture values");
    CHECK(buffer.storageMode == MTLStorageModeShared && buffer.cpuCacheMode == MTLCPUCacheModeDefaultCache &&
          buffer.heap == nil && buffer.heapOffset == 0 && !buffer.isAliasable && buffer.allocatedSize >= 4096 &&
          (buffer.resourceOptions & MTLResourceStorageModeMask) == MTLResourceStorageModeShared, @"buffer values");
    CHECK([buffer setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateNonVolatile, @"purgeable");

    MTLSamplerDescriptor *sm = [MTLSamplerDescriptor new];
    CHECK([[device newSamplerStateWithDescriptor:sm] conformsToProtocol:@protocol(MTLSamplerState)], @"sampler");
    MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
    ds.label = @"ds";
    CHECK([[device newDepthStencilStateWithDescriptor:ds] conformsToProtocol:@protocol(MTLDepthStencilState)],
          @"depth stencil");
    CHECK([[device newFence] conformsToProtocol:@protocol(MTLFence)], @"fence");
    CHECK([[device newEvent] conformsToProtocol:@protocol(MTLEvent)], @"event");
    CHECK([[device newSharedEvent] conformsToProtocol:@protocol(MTLSharedEvent)], @"shared event");

    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.size = 1 << 20;
    hd.storageMode = MTLStorageModePrivate;
    id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
    CHECK([heap conformsToProtocol:@protocol(MTLHeap)], @"heap protocols");
    id<MTLBuffer> hb = [heap newBufferWithLength:4096 options:MTLResourceStorageModePrivate];
    CHECK(hb.heap == heap && hb.storageMode == MTLStorageModePrivate, @"heap buffer");
    [hb makeAliasable];
    CHECK(hb.isAliasable, @"aliasable");

    MTLCommandBufferDescriptor *cd = [MTLCommandBufferDescriptor new];
    cd.retainedReferences = NO;
    cd.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
    id<MTLCommandBuffer> cb = [queue commandBufferWithDescriptor:cd];
    CHECK([cb conformsToProtocol:@protocol(MTLCommandBuffer)], @"command buffer protocols");
    CHECK(!cb.retainedReferences && cb.errorOptions == cd.errorOptions, @"descriptor values");
    CHECK([queue commandBuffer].retainedReferences, @"retained by default");
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    CHECK([blit conformsToProtocol:@protocol(MTLBlitCommandEncoder)] &&
          [blit conformsToProtocol:@protocol(MTLCommandEncoder)], @"blit protocols");
    [blit pushDebugGroup:@"g"];
    [blit fillBuffer:buffer range:NSMakeRange(0, 4096) value:7];
    [blit popDebugGroup];
    [blit endEncoding];
    CHECK(![(id<GmResourceCompletion>)buffer isComplete], @"recorded buffer must not be complete");
    CHECK(run_cb(cb), @"fill");
    [(id<GmResourceCompletion>)buffer waitUntilComplete];
    CHECK([(id<GmResourceCompletion>)buffer isComplete] && ((uint8_t *)buffer.contents)[4095] == 7, @"complete after retirement");
    CHECK(cb.GPUStartTime > 0 && cb.GPUEndTime >= cb.GPUStartTime && cb.kernelStartTime > 0 &&
          cb.kernelEndTime >= cb.kernelStartTime, @"times %f %f %f %f", cb.kernelStartTime, cb.kernelEndTime,
          cb.GPUStartTime, cb.GPUEndTime);

    CHECK(device.maxThreadgroupMemoryLength == 65536 && device.maxBufferLength > 0 &&
          [device supportsTextureSampleCount:4] && ![device supportsTextureSampleCount:3], @"limits");
    CHECK(device.architecture.name.length, @"architecture");
    MTLTimestamp cpu = 0, gpu = 0;
    [device sampleTimestamps:&cpu gpuTimestamp:&gpu];
    CHECK(device.queryTimestampFrequency > 0, @"timestamp frequency");

    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:
        @"kernel void nop() {}" options:nil error:&error];
    CHECK([lib conformsToProtocol:@protocol(MTLLibrary)], @"library %@", error);
    id<MTLFunction> fn = [lib newFunctionWithName:@"nop"];
    CHECK([fn conformsToProtocol:@protocol(MTLFunction)], @"function");
    __block id<MTLComputePipelineState> pso = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [device newComputePipelineStateWithFunction:fn completionHandler:^(id<MTLComputePipelineState> s, NSError *e) {
        (void)e;
        pso = s;
        dispatch_semaphore_signal(done);
    }];
    CHECK(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC)) &&
          [pso conformsToProtocol:@protocol(MTLComputePipelineState)], @"async pipeline");
}

/* The readback is a submission of its own. The GPU time has to include the compute work before it. */
static void command_times(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:
        @"kernel void spin(device uint *o [[buffer(0)]], uint g [[thread_position_in_grid]]) {"
         "uint x = g; for (uint i = 0; i < 4000; i++) x = x * 1664525 + 1013904223; o[g] = x; }" options:nil error:&error];
    id<MTLComputePipelineState> pso =
        [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"spin"] error:&error];
    CHECK(pso, @"spin pipeline %@", error);
    if (!pso) return;
    const NSUInteger count = 1u << 20;
    id<MTLBuffer> buf = [device newBufferWithLength:count * 4 options:MTLResourceStorageModeManaged];
    double best[2] = {1e9, 1e9};
    for (int i = 0; i < 10; i++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:buf offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        if (i & 1) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit synchronizeResource:buf];
            [blit endEncoding];
        }
        CHECK(run_cb(cb), @"spin");
        CHECK(cb.kernelStartTime <= cb.kernelEndTime && cb.kernelEndTime <= cb.GPUStartTime &&
              cb.GPUStartTime <= cb.GPUEndTime, @"order of times");
        best[i & 1] = MIN(best[i & 1], cb.GPUEndTime - cb.GPUStartTime);
    }
    CHECK(best[1] >= best[0], @"GPU time %.0f us with a readback, %.0f us without", best[1] * 1e6, best[0] * 1e6);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2 || ![[NSBundle bundleWithPath:@(argv[1])] load]) return 2;
        NSError *error = nil;
        id<MTLDevice> device = [NSClassFromString(@"GarnetDevice") createDefaultDeviceWithError:&error];
        if (!device) { NSLog(@"no device %@", error); return 1; }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        objects(device, queue);
        command_times(device, queue);
        texture_copies(device, queue, MTLPixelFormatR8Unorm, 1);
        texture_copies(device, queue, MTLPixelFormatRG8Unorm, 2);
        texture_copies(device, queue, MTLPixelFormatRGBA8Unorm, 4);
        texture_copies(device, queue, MTLPixelFormatRGBA16Unorm, 8);
        texture_copies(device, queue, MTLPixelFormatRGBA32Uint, 16);
        mipmaps(device, queue, MTLPixelFormatRGBA8Unorm, MTLTextureType2D);
        mipmaps(device, queue, MTLPixelFormatRGBA8Unorm_sRGB, MTLTextureType2D);
        mipmaps(device, queue, MTLPixelFormatRGBA8Unorm, MTLTextureType2DArray);
        mipmaps(device, queue, MTLPixelFormatRGBA8Unorm, MTLTextureTypeCube);
        mipmaps(device, queue, MTLPixelFormatRGBA8Unorm, MTLTextureType3D);
        mipmaps(device, queue, MTLPixelFormatRGBA8Unorm_sRGB, MTLTextureType3D);
        shared_mips_sampled(device, queue);
        counters(device, queue, MTLStorageModeShared);
        counters(device, queue, MTLStorageModePrivate);
        indirect_commands(device, queue);
        NSLog(@"native protocols: %d failure(s)", failures);
        return failures ? 1 : 0;
    }
}
