// Execute real data through production GarnetDevice fences. Run this in the
// macOS VM against the real RADV/kernel path; the mock scheduler test is
// test-fences.m and does not establish GPU visibility.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <math.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

@interface FenceExecutionCompletion : NSObject {
@public
    dispatch_semaphore_t done;
    _Atomic unsigned callbacks;
    MTLCommandBufferStatus status;
    NSError *error;
}
@end
@implementation FenceExecutionCompletion
@end

static void require(BOOL ok, const char *message) {
    if (!ok) { fprintf(stderr, "FENCE_EXECUTION_FAIL %s\n", message); _exit(1); }
}

static FenceExecutionCompletion *observe(id<MTLCommandBuffer> command) {
    require(command != nil, "command buffer creation");
    FenceExecutionCompletion *observation = [FenceExecutionCompletion new];
    observation->done = dispatch_semaphore_create(0);
    [command addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        observation->status = completed.status;
        observation->error = completed.error;
        atomic_fetch_add(&observation->callbacks, 1);
        dispatch_semaphore_signal(observation->done);
    }];
    return observation;
}

static void await(id<MTLCommandBuffer> command, FenceExecutionCompletion *observation,
                  const char *name) {
    if (dispatch_semaphore_wait(observation->done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)))
        require(NO, name);
    [command waitUntilCompleted];
    usleep(20000);
    require(atomic_load(&observation->callbacks) == 1 &&
            command.status == MTLCommandBufferStatusCompleted && !observation->error, name);
}

static void requirePending(id<MTLCommandBuffer> command, FenceExecutionCompletion *observation,
                           const char *name) {
    usleep(150000);
    require(!atomic_load(&observation->callbacks) &&
            command.status != MTLCommandBufferStatusCompleted, name);
}

static void requirePattern(id<MTLBuffer> buffer, NSUInteger start, NSUInteger size,
                           uint8_t value, const char *name) {
    const uint8_t *bytes = buffer.contents;
    if (!bytes || start > buffer.length || size > buffer.length - start) {
        fprintf(stderr,
                "FENCE_EXECUTION_FAIL %s range=[%lu,%lu) length=%lu expected=0x%02x\n",
                name, (unsigned long)start, (unsigned long)(start + size),
                (unsigned long)buffer.length, value);
        _exit(1);
    }
    for (NSUInteger i = start; i < start + size; ++i) {
        if (bytes[i] != value) {
            fprintf(stderr,
                    "FENCE_EXECUTION_FAIL %s first_bad_offset=%lu actual=0x%02x expected=0x%02x\n",
                    name, (unsigned long)i, bytes[i], value);
            _exit(1);
        }
    }
}

static void requirePixels(id<MTLBuffer> buffer, uint8_t blue, uint8_t green,
                          uint8_t red, uint8_t alpha, const char *name) {
    const uint8_t *bytes = buffer.contents;
    require(bytes && !(buffer.length & 3), name);
    const uint8_t expected[4] = { blue, green, red, alpha };
    for (NSUInteger i = 0; i < buffer.length; i += 4) {
        if (memcmp(bytes + i, expected, 4)) {
            fprintf(stderr,
                    "FENCE_EXECUTION_FAIL %s first_bad_offset=%lu actual=%02x%02x%02x%02x expected=%02x%02x%02x%02x\n",
                    name, (unsigned long)i, bytes[i], bytes[i + 1], bytes[i + 2], bytes[i + 3],
                    expected[0], expected[1], expected[2], expected[3]);
            _exit(1);
        }
    }
}

static id<MTLLibrary> executionLibrary(id<MTLDevice> device) {
    NSString *source =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct FenceOut { float4 position [[position]]; };\n"
         "vertex FenceOut fence_fullscreen_vs(uint vid [[vertex_id]]) {\n"
         "  float2 p[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
         "  FenceOut out; out.position = float4(p[vid], 0.0, 1.0); return out;\n"
         "}\n"
         "fragment float4 fence_solid_fs(FenceOut in [[stage_in]], constant float4 &color [[buffer(0)]]) {\n"
         "  return color;\n"
         "}\n"
         "kernel void fence_increment(device const uint *src [[buffer(0)]],\n"
         "                            device uint *dst [[buffer(1)]],\n"
         "                            uint gid [[thread_position_in_grid]]) {\n"
         "  dst[gid] = src[gid] + 1;\n"
         "}\n"
         "kernel void fence_tex_to_buf(texture2d<float, access::read> tex [[texture(0)]],\n"
         "                             device uint *dst [[buffer(0)]],\n"
         "                             constant uint &seed [[buffer(1)]],\n"
         "                             uint gid [[thread_position_in_grid]]) {\n"
         "  uint x = gid & 15u;\n"
         "  uint y = gid >> 4u;\n"
         "  float4 c = tex.read(uint2(x, y));\n"
         "  uint r = (uint)rint(c.r * 255.0f);\n"
         "  uint g = (uint)rint(c.g * 255.0f);\n"
         "  uint b = (uint)rint(c.b * 255.0f);\n"
         "  uint a = (uint)rint(c.a * 255.0f);\n"
         "  dst[gid] = (r | (g << 8u) | (b << 16u) | (a << 24u)) + seed;\n"
         "}\n"
         "struct HeavyArgs { uint seed; uint loops; };\n"
         "kernel void fence_heavy_buf(device uint *dst [[buffer(0)]],\n"
         "                            constant HeavyArgs &args [[buffer(1)]],\n"
         "                            uint gid [[thread_position_in_grid]]) {\n"
         "  uint v = args.seed ^ (gid * 2654435761u);\n"
         "  for (uint i = 0; i < args.loops; ++i) {\n"
         "    v = (v * 1664525u + 1013904223u) ^ (v >> 16u);\n"
         "  }\n"
         "  dst[gid] = (v & 0u) | (args.seed + gid);\n"
         "}\n"
         "struct SparseWriteArgs { uint seed; uint loops; };\n"
         "kernel void fence_sparse_write(texture2d<float, access::write> tex [[texture(0)]],\n"
         "                               constant SparseWriteArgs &args [[buffer(0)]],\n"
         "                               uint2 tid [[thread_position_in_grid]]) {\n"
         "  uint v = args.seed ^ (tid.x * 374761393u + tid.y * 668265263u);\n"
         "  for (uint i = 0; i < args.loops; ++i) {\n"
         "    v = (v * 1664525u + 1013904223u) ^ (v >> 15u);\n"
         "  }\n"
         "  uint r = ((args.seed * 7u + 19u) & 0xFFu) | (v & 0u);\n"
         "  uint g = ((args.seed * 13u + 41u) & 0xFFu);\n"
         "  uint b = ((args.seed * 29u + 73u) & 0xFFu);\n"
         "  tex.write(float4(float(r) / 255.0f, float(g) / 255.0f, float(b) / 255.0f, 1.0f), tid);\n"
         "}\n";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    require(library != nil && error == nil, "shader library compilation");
    return library;
}

static void renderToBlit(id<MTLDevice> device, id<MTLCommandQueue> queue,
                         id<MTLLibrary> library) {
    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [library newFunctionWithName:@"fence_fullscreen_vs"];
    descriptor.fragmentFunction = [library newFunctionWithName:@"fence_solid_fs"];
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    NSError *error = nil;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
    require(pipeline && !error, "render pipeline");

    const NSUInteger width = 16, height = 16;
    MTLTextureDescriptor *textureDescriptor =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                            width:width height:height mipmapped:NO];
    textureDescriptor.storageMode = MTLStorageModePrivate;
    textureDescriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target = [device newTextureWithDescriptor:textureDescriptor];
    id<MTLBuffer> readback = [device newBufferWithLength:width * height * 4
                                                options:MTLResourceStorageModeShared];
    id<MTLFence> fence = [device newFence];
    require(target && readback && fence, "render-to-blit resources");
    memset(readback.contents, 0xa5, readback.length);

    id<MTLCommandBuffer> command = [queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    id<MTLRenderCommandEncoder> render = [command renderCommandEncoderWithDescriptor:pass];
    require(render != nil, "render encoder");
    float color[4] = { 0.125f, 0.375f, 0.625f, 1.0f };
    [render setRenderPipelineState:pipeline];
    [render setViewport:(MTLViewport){ 0, 0, width, height, 0, 1 }];
    [render setScissorRect:(MTLScissorRect){ 0, 0, width, height }];
    [render setFragmentBytes:color length:sizeof color atIndex:0];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [render updateFence:fence afterStages:MTLRenderStageFragment];
    [render endEncoding];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    require(blit != nil, "render consumer blit encoder");
    [blit waitForFence:fence];
    [blit copyFromTexture:target sourceSlice:0 sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                 toBuffer:readback destinationOffset:0 destinationBytesPerRow:width * 4
      destinationBytesPerImage:readback.length];
    [blit endEncoding];
    FenceExecutionCompletion *completion = observe(command);
    [command commit];
    await(command, completion, "render-to-blit completion");

    const uint8_t *pixels = readback.contents;
    const uint8_t expected[4] = { 159, 96, 32, 255 };
    for (NSUInteger i = 0; i < width * height; ++i)
        require(!memcmp(pixels + i * 4, expected, 4), "render-to-blit pixels");
    printf("FENCE_EXECUTION_CASE_PASS render_to_blit pixels=%lu\n",
           (unsigned long)(width * height));
}

static void clearOnlyProducer(id<MTLDevice> device, id<MTLCommandQueue> producerQueue,
                              id<MTLCommandQueue> consumerQueue,
                              id<MTLCommandQueue> setupQueue) {
    const NSUInteger width = 16, height = 16;
    MTLTextureDescriptor *descriptor =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                            width:width height:height mipmapped:NO];
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target = [device newTextureWithDescriptor:descriptor];
    id<MTLBuffer> readback =
        [device newBufferWithLength:width * height * 4 options:MTLResourceStorageModeShared];
    id<MTLFence> clearFence = [device newFence];
    id<MTLSharedEvent> gate = [device newSharedEvent];
    require(target && readback && clearFence && gate,
            "clear-only fence resources");

    MTLRenderPassDescriptor *setupPass = [MTLRenderPassDescriptor renderPassDescriptor];
    setupPass.colorAttachments[0].texture = target;
    setupPass.colorAttachments[0].loadAction = MTLLoadActionClear;
    setupPass.colorAttachments[0].storeAction = MTLStoreActionStore;
    setupPass.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0.0, 0.0, 1.0);
    id<MTLCommandBuffer> setup = [setupQueue commandBuffer];
    id<MTLRenderCommandEncoder> setupEncoder =
        [setup renderCommandEncoderWithDescriptor:setupPass];
    require(setupEncoder != nil, "clear-only setup encoder");
    [setupEncoder endEncoding];
    FenceExecutionCompletion *setupCompletion = observe(setup);
    [setup commit];
    await(setup, setupCompletion, "clear-only setup");

    MTLRenderPassDescriptor *producePass = [MTLRenderPassDescriptor renderPassDescriptor];
    producePass.colorAttachments[0].texture = target;
    producePass.colorAttachments[0].loadAction = MTLLoadActionClear;
    producePass.colorAttachments[0].storeAction = MTLStoreActionStore;
    producePass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
    id<MTLCommandBuffer> producer = [producerQueue commandBuffer];
    id<MTLRenderCommandEncoder> produce =
        [producer renderCommandEncoderWithDescriptor:producePass];
    require(produce != nil, "clear-only producer encoder");
    [produce updateFence:clearFence afterStages:MTLRenderStageFragment];
    [produce endEncoding];
    [producer encodeWaitForEvent:gate value:1];
    FenceExecutionCompletion *producerCompletion = observe(producer);
    [producer commit];

    id<MTLCommandBuffer> consumer = [consumerQueue commandBuffer];
    id<MTLBlitCommandEncoder> consume = [consumer blitCommandEncoder];
    [consume waitForFence:clearFence];
    [consume copyFromTexture:target sourceSlice:0 sourceLevel:0
                sourceOrigin:MTLOriginMake(0, 0, 0)
                  sourceSize:MTLSizeMake(width, height, 1)
                      toBuffer:readback destinationOffset:0
        destinationBytesPerRow:width * 4
     destinationBytesPerImage:readback.length];
    [consume endEncoding];
    FenceExecutionCompletion *consumerCompletion = observe(consumer);
    [consumer commit];

    await(consumer, consumerCompletion, "clear-only fence consumer");
    requirePending(producer, producerCompletion, "clear-only producer gate");
    requirePixels(readback, 255, 0, 0, 255, "clear-only load preceded fence update");

    gate.signaledValue = 1;
    await(producer, producerCompletion, "clear-only producer completion");
    printf("FENCE_EXECUTION_CASE_PASS clear_only_producer pixels=%lu event_gate\n",
           (unsigned long)(width * height));
}

static void freshFenceWaitNoUpdate(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    enum { bytes = 1024 };
    id<MTLBuffer> source =
        [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> destination =
        [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLFence> fence = [device newFence];
    require(source && destination && fence, "fresh-fence wait resources");
    memset(source.contents, 0xa5, source.length);
    memset(destination.contents, 0x5a, destination.length);

    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> encoder = [command blitCommandEncoder];
    require(encoder != nil, "fresh-fence wait blit encoder");
    [encoder waitForFence:fence];
    [encoder fillBuffer:source range:NSMakeRange(0, bytes) value:0x6d];
    [encoder copyFromBuffer:source sourceOffset:0 toBuffer:destination destinationOffset:0 size:bytes];
    [encoder endEncoding];
    FenceExecutionCompletion *completion = observe(command);
    [command commit];
    await(command, completion, "fresh-fence wait completion");
    requirePattern(source, 0, bytes, 0x6d, "fresh-fence wait source fill");
    requirePattern(destination, 0, bytes, 0x6d, "fresh-fence wait full copy");
    printf("FENCE_EXECUTION_CASE_PASS fresh_fence_wait no_prior_update bytes=%d\n", bytes);
}

static void blitComputeBlit(id<MTLDevice> device, id<MTLCommandQueue> queue,
                            id<MTLLibrary> library) {
    const NSUInteger words = 64, bytes = words * sizeof(uint32_t);
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline =
        [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fence_increment"]
                                              error:&error];
    require(pipeline && !error, "compute pipeline");
    id<MTLBuffer> seed = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> input = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> output = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> readback = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLFence> afterCopy = [device newFence];
    id<MTLFence> afterCompute = [device newFence];
    require(seed && input && output && readback && afterCopy && afterCompute,
            "blit-compute-blit resources");
    for (NSUInteger i = 0; i < words; ++i) ((uint32_t *)seed.contents)[i] = 1;
    memset(readback.contents, 0xa5, bytes);

    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> copy = [command blitCommandEncoder];
    [copy copyFromBuffer:seed sourceOffset:0 toBuffer:input destinationOffset:0 size:bytes];
    [copy updateFence:afterCopy];
    [copy endEncoding];
    id<MTLComputeCommandEncoder> compute = [command computeCommandEncoder];
    [compute waitForFence:afterCopy];
    [compute setComputePipelineState:pipeline];
    [compute setBuffer:input offset:0 atIndex:0];
    [compute setBuffer:output offset:0 atIndex:1];
    [compute dispatchThreads:MTLSizeMake(words, 1, 1)
        threadsPerThreadgroup:MTLSizeMake(words, 1, 1)];
    [compute updateFence:afterCompute];
    [compute endEncoding];
    copy = [command blitCommandEncoder];
    [copy waitForFence:afterCompute];
    [copy copyFromBuffer:output sourceOffset:0 toBuffer:readback destinationOffset:0 size:bytes];
    [copy endEncoding];
    FenceExecutionCompletion *completion = observe(command);
    [command commit];
    await(command, completion, "blit-compute-blit completion");

    for (NSUInteger i = 0; i < words; ++i)
        require(((uint32_t *)readback.contents)[i] == 2, "blit-compute-blit values");
    printf("FENCE_EXECUTION_CASE_PASS blit_compute_blit words=%lu\n", (unsigned long)words);
}

static void crossCommandBuffer(id<MTLDevice> device, id<MTLCommandQueue> producerQueue,
                               id<MTLCommandQueue> consumerQueue) {
    enum { bytes = 1024, guard = 256, payload = 512 };
    id<MTLBuffer> src = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLFence> fence = [device newFence];
    id<MTLSharedEvent> gate = [device newSharedEvent];
    require(src && dst && fence && gate, "cross-command-buffer resources");
    memset(src.contents, 0xa5, bytes);
    memset(dst.contents, 0x5a, bytes);

    id<MTLCommandBuffer> producer = [producerQueue commandBuffer];
    id<MTLBlitCommandEncoder> produce = [producer blitCommandEncoder];
    [produce fillBuffer:src range:NSMakeRange(guard, payload) value:0x37];
    [produce updateFence:fence];
    [produce endEncoding];
    [producer encodeWaitForEvent:gate value:1];
    FenceExecutionCompletion *producerCompletion = observe(producer);
    [producer commit];

    id<MTLCommandBuffer> consumer = [consumerQueue commandBuffer];
    id<MTLBlitCommandEncoder> consume = [consumer blitCommandEncoder];
    [consume waitForFence:fence];
    [consume copyFromBuffer:src sourceOffset:guard toBuffer:dst destinationOffset:guard size:payload];
    [consume endEncoding];
    FenceExecutionCompletion *consumerCompletion = observe(consumer);
    [consumer commit];

    await(consumer, consumerCompletion, "cross-command-buffer consumer");
    requirePattern(dst, guard, payload, 0x37, "cross-command-buffer payload");
    requirePending(producer, producerCompletion, "producer terminal fence");
    gate.signaledValue = 1;
    await(producer, producerCompletion, "cross-command-buffer producer terminal");
    requirePattern(src, 0, guard, 0xa5, "cross-command-buffer source guard");
    requirePattern(src, guard + payload, bytes - guard - payload, 0xa5,
                   "cross-command-buffer source tail");
    requirePattern(dst, 0, guard, 0x5a, "cross-command-buffer destination guard");
    requirePattern(dst, guard + payload, bytes - guard - payload, 0x5a,
                   "cross-command-buffer destination tail");
    printf("FENCE_EXECUTION_CASE_PASS cross_command_buffer producer_first update_before_wait guards\n");
}

static void iosurfaceFence(id<MTLDevice> device, id<MTLCommandQueue> producerQueue,
                           id<MTLCommandQueue> consumerQueue) {
    const NSUInteger width = 64, height = 8, pitch = 256;
    const NSUInteger imageBytes = pitch * height, bytes = imageBytes + 512, offset = 256;
    NSDictionary *properties = @{
        (id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(pitch),
        (id)kIOSurfaceAllocSize: @(pitch * height), (id)kIOSurfacePixelFormat: @0x42475241
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(surface != NULL, "IOSurface creation");
    MTLTextureDescriptor *descriptor =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                            width:width height:height mipmapped:NO];
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
    id<MTLBuffer> src = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLFence> fence = [device newFence];
    id<MTLSharedEvent> producerReady = [device newSharedEvent];
    id<MTLSharedEvent> cpuReady = [device newSharedEvent];
    id<MTLSharedEvent> producerGate = [device newSharedEvent];
    require(texture && src && dst && fence && producerReady && cpuReady && producerGate,
            "IOSurface fence resources");
    memset(src.contents, 0x37, bytes);
    memset(dst.contents, 0x5e, bytes);
    require(IOSurfaceLock(surface, 0, NULL) == kIOReturnSuccess, "IOSurface initial lock");
    memset(IOSurfaceGetBaseAddress(surface), 0x24, imageBytes);
    require(IOSurfaceUnlock(surface, 0, NULL) == kIOReturnSuccess, "IOSurface initial unlock");

    id<MTLCommandBuffer> producer = [producerQueue commandBuffer];
    id<MTLBlitCommandEncoder> write = [producer blitCommandEncoder];
    [write copyFromBuffer:src sourceOffset:offset sourceBytesPerRow:pitch sourceBytesPerImage:imageBytes
        sourceSize:MTLSizeMake(width, height, 1) toTexture:texture destinationSlice:0
        destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [write updateFence:fence];
    [write endEncoding];
    [producer encodeSignalEvent:producerReady value:1];
    [producer encodeWaitForEvent:producerGate value:1];
    FenceExecutionCompletion *producerCompletion = observe(producer);
    [producer commit];

    id<MTLCommandBuffer> consumer = [consumerQueue commandBuffer];
    id<MTLBlitCommandEncoder> wait = [consumer blitCommandEncoder];
    [wait waitForFence:fence];
    [wait endEncoding];
    [consumer encodeWaitForEvent:cpuReady value:1];
    id<MTLBlitCommandEncoder> readback = [consumer blitCommandEncoder];
    [readback copyFromTexture:texture sourceSlice:0 sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
                     toBuffer:dst destinationOffset:offset destinationBytesPerRow:pitch
          destinationBytesPerImage:imageBytes];
    [readback endEncoding];
    FenceExecutionCompletion *consumerCompletion = observe(consumer);
    [consumer commit];

    require([producerReady waitUntilSignaledValue:1 timeoutMS:5000],
            "producerReady notification");
    require(IOSurfaceLock(surface, 0, NULL) == kIOReturnSuccess, "IOSurface GPU-result lock");
    uint8_t *base = IOSurfaceGetBaseAddress(surface);
    require(base != NULL, "IOSurface mapping");
    for (NSUInteger i = 0; i < imageBytes; ++i) require(base[i] == 0x37, "IOSurface GPU writeback");
    memset(base, 0x82, imageBytes / 2);
    require(IOSurfaceUnlock(surface, 0, NULL) == kIOReturnSuccess, "IOSurface CPU-result unlock");

    cpuReady.signaledValue = 1;
    await(consumer, consumerCompletion, "IOSurface fence consumer");
    requirePending(producer, producerCompletion, "IOSurface producer terminal gate");
    requirePattern(dst, offset, imageBytes / 2, 0x82,
                   "IOSurface CPU update readback");
    requirePattern(dst, offset + imageBytes / 2, imageBytes / 2, 0x37,
                   "IOSurface untouched half");
    requirePattern(dst, 0, offset, 0x5e, "IOSurface destination guard");
    requirePattern(dst, offset + imageBytes, bytes - offset - imageBytes, 0x5e,
                   "IOSurface destination tail");
    producerGate.signaledValue = 1;
    await(producer, producerCompletion, "IOSurface producer terminal");
    printf("FENCE_EXECUTION_CASE_PASS iosurface_fence path=%s producer_first cpu_update guards\n",
           getenv("RDNA4M_IOS_PATH") ? getenv("RDNA4M_IOS_PATH") : "a");
    CFRelease(surface);
}

static BOOL spiIsComplete(id res) {
    return ((BOOL (*)(id, SEL))objc_msgSend)(res, sel_registerName("isComplete"));
}

static BOOL spiIsWriteComplete(id res) {
    return ((BOOL (*)(id, SEL))objc_msgSend)(res, sel_registerName("isWriteComplete"));
}

static void spiWaitUntilComplete(id res) {
    ((void (*)(id, SEL))objc_msgSend)(res, sel_registerName("waitUntilComplete"));
}

static NSUInteger spiUnfilteredOptions(id res) {
    return ((NSUInteger (*)(id, SEL))objc_msgSend)(res, sel_registerName("unfilteredResourceOptions"));
}

static BOOL spiDoesAliasAny(id res, const id __unsafe_unretained *arr, NSUInteger count) {
    return ((BOOL (*)(id, SEL, const id __unsafe_unretained *, NSUInteger))objc_msgSend)(
        res, sel_registerName("doesAliasAnyResources:count:"), arr, count);
}

static BOOL spiDoesAliasAll(id res, const id __unsafe_unretained *arr, NSUInteger count) {
    return ((BOOL (*)(id, SEL, const id __unsafe_unretained *, NSUInteger))objc_msgSend)(
        res, sel_registerName("doesAliasAllResources:count:"), arr, count);
}

static void multiQueueFenceStress(id<MTLDevice> device,
                                  id<MTLCommandQueue> q1,
                                  id<MTLCommandQueue> q2,
                                  id<MTLCommandQueue> q3,
                                  id<MTLLibrary> library) {
    const NSUInteger width = 16, height = 16, words = width * height;
    const NSUInteger bytes = words * sizeof(uint32_t);
    const NSUInteger iterations = 64;

    NSError *error = nil;
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [library newFunctionWithName:@"fence_fullscreen_vs"];
    rpd.fragmentFunction = [library newFunctionWithName:@"fence_solid_fs"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> renderPso = [device newRenderPipelineStateWithDescriptor:rpd error:&error];
    require(renderPso && !error, "multi-queue stress render pipeline");

    id<MTLComputePipelineState> texToBufPso =
        [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fence_tex_to_buf"]
                                              error:&error];
    require(texToBufPso && !error, "multi-queue stress tex_to_buf pipeline");

    id<MTLComputePipelineState> incPso =
        [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fence_increment"]
                                              error:&error];
    require(incPso && !error, "multi-queue stress increment pipeline");

    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:width height:height mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> texA = [device newTextureWithDescriptor:td];
    id<MTLBuffer> bufA = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> bufB = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> bufC = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> readback = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLFence> fRenderToComp = [device newFence];
    id<MTLFence> fCompToPm4 = [device newFence];
    id<MTLFence> fCompToBlit = [device newFence];
    id<MTLFence> fBlitToRead = [device newFence];
    require(texA && bufA && bufB && bufC && readback &&
            fRenderToComp && fCompToPm4 && fCompToBlit && fBlitToRead,
            "multi-queue stress resources");

    for (NSUInteger iter = 0; iter < iterations; ++iter) {
        const uint32_t r = (uint32_t)((iter * 3u + 17u) & 0xFFu);
        const uint32_t g = (uint32_t)((iter * 5u + 53u) & 0xFFu);
        const uint32_t b = (uint32_t)((iter * 11u + 97u) & 0xFFu);
        const uint32_t a = 255u;
        const uint32_t seed = (uint32_t)(iter * 17u + 3u);
        const uint32_t packed = r | (g << 8u) | (b << 16u) | (a << 24u);
        const uint32_t expected = packed + seed + 2u;
        float color[4] = { (float)r / 255.0f, (float)g / 255.0f, (float)b / 255.0f, 1.0f };
        memset(readback.contents, 0xCC, bytes);

        /* Queue A: Render -> updateFence:afterStages: */
        id<MTLCommandBuffer> cbRender = [q1 commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texA;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLRenderCommandEncoder> re = [cbRender renderCommandEncoderWithDescriptor:pass];
        require(re != nil, "multi-queue stress render encoder");
        [re setRenderPipelineState:renderPso];
        [re setViewport:(MTLViewport){ 0, 0, width, height, 0, 1 }];
        [re setScissorRect:(MTLScissorRect){ 0, 0, width, height }];
        [re setFragmentBytes:color length:sizeof(color) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re updateFence:fRenderToComp afterStages:MTLRenderStageFragment];
        [re endEncoding];
        [cbRender commit];

        /* Queue B: Canonical texture->buffer compute -> updateFence: */
        id<MTLCommandBuffer> cbComp1 = [q2 commandBuffer];
        id<MTLComputeCommandEncoder> ce1 = [cbComp1 computeCommandEncoder];
        require(ce1 != nil, "multi-queue stress compute1 encoder");
        [ce1 waitForFence:fRenderToComp];
        [ce1 setComputePipelineState:texToBufPso];
        [ce1 setTexture:texA atIndex:0];
        [ce1 setBuffer:bufA offset:0 atIndex:0];
        [ce1 setBytes:&seed length:sizeof(seed) atIndex:1];
        [ce1 dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce1 updateFence:fCompToPm4];
        [ce1 endEncoding];
        [cbComp1 commit];

        /* Queue B: Buffer-only PM4-eligible compute -> waitForFence:/updateFence: */
        id<MTLCommandBuffer> cbComp2 = [q2 commandBuffer];
        id<MTLComputeCommandEncoder> ce2 = [cbComp2 computeCommandEncoder];
        require(ce2 != nil, "multi-queue stress compute2 encoder");
        [ce2 waitForFence:fCompToPm4];
        [ce2 setComputePipelineState:incPso];
        [ce2 setBuffer:bufA offset:0 atIndex:0];
        [ce2 setBuffer:bufB offset:0 atIndex:1];
        [ce2 dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce2 updateFence:fCompToBlit];
        [ce2 endEncoding];
        [cbComp2 commit];

        /* Queue C: Blit -> waitForFence:/updateFence: */
        id<MTLCommandBuffer> cbBlit = [q3 commandBuffer];
        id<MTLBlitCommandEncoder> be = [cbBlit blitCommandEncoder];
        require(be != nil, "multi-queue stress blit encoder");
        [be waitForFence:fCompToBlit];
        [be copyFromBuffer:bufB sourceOffset:0 toBuffer:bufC destinationOffset:0 size:bytes];
        [be updateFence:fBlitToRead];
        [be endEncoding];
        [cbBlit commit];

        /* Queue A: Readback compute -> waitForFence: */
        id<MTLCommandBuffer> cbRead = [q1 commandBuffer];
        id<MTLComputeCommandEncoder> ceRead = [cbRead computeCommandEncoder];
        require(ceRead != nil, "multi-queue stress readback compute encoder");
        [ceRead waitForFence:fBlitToRead];
        [ceRead setComputePipelineState:incPso];
        [ceRead setBuffer:bufC offset:0 atIndex:0];
        [ceRead setBuffer:readback offset:0 atIndex:1];
        [ceRead dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ceRead endEncoding];
        FenceExecutionCompletion *done = observe(cbRead);
        [cbRead commit];
        await(cbRead, done, "multi-queue stress readback completion");

        const uint32_t *outWords = (const uint32_t *)readback.contents;
        for (NSUInteger i = 0; i < words; ++i) {
            if (outWords[i] != expected) {
                fprintf(stderr,
                        "FENCE_EXECUTION_FAIL multi_queue_stress iter=%lu idx=%lu actual=0x%08x expected=0x%08x\n",
                        (unsigned long)iter, (unsigned long)i, outWords[i], expected);
                _exit(1);
            }
        }
    }

    /* Optional MetalFX spatial scaler fence ordering check when framework is present. */
    BOOL metalfxTested = NO;
    void *mfx = dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_LAZY);
    Class mfxDescCls = mfx ? objc_getClass("MTLFXSpatialScalerDescriptor") : Nil;
    if (mfxDescCls && [mfxDescCls respondsToSelector:sel_registerName("supportsDevice:")]) {
        BOOL supported = ((BOOL (*)(id, SEL, id))objc_msgSend)(
            mfxDescCls, sel_registerName("supportsDevice:"), device);
        if (supported) {
            const NSUInteger inW = 64, inH = 64, outW = 128, outH = 128;
            MTLTextureDescriptor *inTd =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:inW height:inH mipmapped:NO];
            inTd.storageMode = MTLStorageModePrivate;
            inTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            MTLTextureDescriptor *outTd =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:outW height:outH mipmapped:NO];
            outTd.storageMode = MTLStorageModePrivate;
            outTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> texIn = [device newTextureWithDescriptor:inTd];
            id<MTLTexture> texOut = [device newTextureWithDescriptor:outTd];
            id<MTLBuffer> mfxRead = [device newBufferWithLength:outW * outH * 4
                                                        options:MTLResourceStorageModeShared];
            id<MTLFence> fMfx = [device newFence];
            id desc = [[mfxDescCls alloc] init];
            ((void (*)(id, SEL, MTLPixelFormat))objc_msgSend)(desc, sel_registerName("setColorTextureFormat:"), MTLPixelFormatBGRA8Unorm);
            ((void (*)(id, SEL, MTLPixelFormat))objc_msgSend)(desc, sel_registerName("setOutputTextureFormat:"), MTLPixelFormatBGRA8Unorm);
            ((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setInputWidth:"), inW);
            ((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setInputHeight:"), inH);
            ((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setOutputWidth:"), outW);
            ((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setOutputHeight:"), outH);
            ((void (*)(id, SEL, NSUInteger))objc_msgSend)(desc, sel_registerName("setColorProcessingMode:"), (NSUInteger)0u);
            id scaler = ((id (*)(id, SEL, id))objc_msgSend)(desc, sel_registerName("newSpatialScalerWithDevice:"), device);
            if (scaler && texIn && texOut && mfxRead && fMfx) {
                memset(mfxRead.contents, 0x00, mfxRead.length);
                float mfxColor[4] = { 0.25f, 0.50f, 0.75f, 1.0f };
                id<MTLCommandBuffer> cb1 = [q1 commandBuffer];
                MTLRenderPassDescriptor *mp = [MTLRenderPassDescriptor renderPassDescriptor];
                mp.colorAttachments[0].texture = texIn;
                mp.colorAttachments[0].loadAction = MTLLoadActionClear;
                mp.colorAttachments[0].storeAction = MTLStoreActionStore;
                mp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                id<MTLRenderCommandEncoder> mre = [cb1 renderCommandEncoderWithDescriptor:mp];
                [mre setRenderPipelineState:renderPso];
                [mre setViewport:(MTLViewport){ 0, 0, inW, inH, 0, 1 }];
                [mre setScissorRect:(MTLScissorRect){ 0, 0, inW, inH }];
                [mre setFragmentBytes:mfxColor length:sizeof(mfxColor) atIndex:0];
                [mre drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [mre updateFence:fMfx afterStages:MTLRenderStageFragment];
                [mre endEncoding];
                [cb1 commit];

                id<MTLCommandBuffer> cb2 = [q2 commandBuffer];
                ((void (*)(id, SEL, id))objc_msgSend)(scaler, sel_registerName("setColorTexture:"), texIn);
                ((void (*)(id, SEL, id))objc_msgSend)(scaler, sel_registerName("setOutputTexture:"), texOut);
                ((void (*)(id, SEL, id))objc_msgSend)(scaler, sel_registerName("setFence:"), fMfx);
                ((void (*)(id, SEL, id))objc_msgSend)(scaler, sel_registerName("encodeToCommandBuffer:"), cb2);
                id<MTLBlitCommandEncoder> mbe = [cb2 blitCommandEncoder];
                [mbe copyFromTexture:texOut sourceSlice:0 sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(outW, outH, 1)
                            toBuffer:mfxRead destinationOffset:0 destinationBytesPerRow:outW * 4
             destinationBytesPerImage:outW * outH * 4];
                [mbe endEncoding];
                FenceExecutionCompletion *mfxDone = observe(cb2);
                [cb2 commit];
                await(cb2, mfxDone, "metalfx spatial scaler fence completion");

                const uint8_t *px = (const uint8_t *)mfxRead.contents + ((outH / 2) * outW + (outW / 2)) * 4;
                require(abs((int)px[0] - 191) <= 4 && abs((int)px[1] - 128) <= 4 && abs((int)px[2] - 64) <= 4,
                        "metalfx spatial scaler fence pixel mismatch");
                metalfxTested = YES;
            }
        }
    }
    printf("FENCE_EXECUTION_CASE_PASS multi_queue_fence_stress iterations=%lu metalfx=%d\n",
           (unsigned long)iterations, metalfxTested ? 1 : 0);
}

static void sparseAndMtl4TensorCompletionStress(id<MTLDevice> device,
                                                id<MTLCommandQueue> q1,
                                                id<MTLCommandQueue> q2,
                                                id<MTLLibrary> library) {
    NSError *error = nil;
    id<MTLComputePipelineState> sparseWritePso =
        [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fence_sparse_write"]
                                              error:&error];
    require(sparseWritePso && !error, "sparse completion stress write pipeline");
    id<MTLComputePipelineState> heavyBufPso =
        [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fence_heavy_buf"]
                                              error:&error];
    require(heavyBufPso && !error, "tensor completion stress heavy buffer pipeline");

    /* Part A: RDNA4SparseTexture completion-tracking stress (24 rapid async iterations). */
    const NSUInteger sparseIters = 24;
    NSUInteger sparseInFlightHits = 0;
    const MTLSize tileSize = [device sparseTileSizeWithTextureType:MTLTextureType2D
                                                       pixelFormat:MTLPixelFormatRGBA8Unorm
                                                       sampleCount:1];
    require(tileSize.width > 0 && tileSize.height > 0, "sparse tile size query");

    MTLHeapDescriptor *shd = [MTLHeapDescriptor new];
    shd.type = MTLHeapTypeSparse;
    shd.storageMode = MTLStorageModePrivate;
    shd.size = 16u * 65536u;
    id<MTLHeap> sparseHeap = [device newHeapWithDescriptor:shd];
    require(sparseHeap != nil, "sparse heap allocation");

    MTLTextureDescriptor *std =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:tileSize.width * 2u
                                                          height:tileSize.height * 2u
                                                       mipmapped:YES];
    std.mipmapLevelCount = 4u;
    std.storageMode = MTLStorageModePrivate;
    std.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> sparseTex = [sparseHeap newTextureWithDescriptor:std];
    require(sparseTex != nil && sparseTex.isSparse, "sparse texture creation");
    require(spiUnfilteredOptions(sparseTex) == (NSUInteger)sparseTex.resourceOptions,
            "sparse texture unfilteredResourceOptions mismatch");
    if ([sparseTex respondsToSelector:sel_registerName("canGenerateMipmapLevels")]) {
        BOOL canMip = ((BOOL (*)(id, SEL))objc_msgSend)(sparseTex, sel_registerName("canGenerateMipmapLevels"));
        require(!canMip, "sparse texture canGenerateMipmapLevels must be NO");
    }

    id<MTLTexture> sparseView = [sparseTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                             textureType:MTLTextureType2D
                                                                  levels:NSMakeRange(0, 1)
                                                                  slices:NSMakeRange(0, 1)];
    require(sparseView != nil, "sparse texture view creation");

    id<MTLFence> mapFence = [device newFence];
    {
        id<MTLCommandBuffer> cbMap = [q1 commandBuffer];
        id<MTLResourceStateCommandEncoder> rse = [cbMap resourceStateCommandEncoder];
        require(rse != nil, "sparse resourceStateCommandEncoder");
        [rse updateTextureMapping:sparseTex mode:MTLSparseTextureMappingModeMap
                           region:MTLRegionMake2D(0, 0, 1, 1) mipLevel:0 slice:0];
        [rse updateFence:mapFence];
        [rse endEncoding];
        FenceExecutionCompletion *mapDone = observe(cbMap);
        [cbMap commit];
        await(cbMap, mapDone, "sparse tile map completion");
    }

    id<MTLBuffer> sparseRead = [device newBufferWithLength:256u options:MTLResourceStorageModeShared];
    require(sparseRead != nil, "sparse readback buffer");
    require(spiIsComplete(sparseTex) && spiIsWriteComplete(sparseTex),
            "idle sparse texture should start complete");

    typedef struct { uint32_t seed; uint32_t loops; } SparseWriteArgs;
    for (NSUInteger iter = 0; iter < sparseIters; ++iter) {
        const SparseWriteArgs args = { (uint32_t)(iter + 1u), 4096u };
        id<MTLCommandBuffer> cbW = [q1 commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cbW computeCommandEncoder];
        if (iter == 0) [ce waitForFence:mapFence];
        [ce setComputePipelineState:sparseWritePso];
        [ce setTexture:sparseView atIndex:0];
        [ce setBytes:&args length:sizeof(args) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(tileSize.width, tileSize.height, 1)
      threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [ce endEncoding];

        require(!spiIsComplete(sparseTex) && !spiIsWriteComplete(sparseTex) &&
                !spiIsComplete(sparseView) && !spiIsWriteComplete(sparseView),
                "sparse texture must report incomplete while uncommitted");

        [cbW commit];
        if (!spiIsComplete(sparseTex)) sparseInFlightHits++;
        spiWaitUntilComplete(sparseView);
        require(spiIsComplete(sparseTex) && spiIsWriteComplete(sparseTex) &&
                spiIsComplete(sparseView) && spiIsWriteComplete(sparseView),
                "sparse texture must report complete after waitUntilComplete");

        memset(sparseRead.contents, 0x00, 256u);
        id<MTLCommandBuffer> cbR = [q2 commandBuffer];
        id<MTLBlitCommandEncoder> be = [cbR blitCommandEncoder];
        [be copyFromTexture:sparseTex sourceSlice:0 sourceLevel:0
               sourceOrigin:MTLOriginMake(8, 8, 0) sourceSize:MTLSizeMake(4, 1, 1)
                   toBuffer:sparseRead destinationOffset:0 destinationBytesPerRow:256
    destinationBytesPerImage:256];
        [be endEncoding];
        FenceExecutionCompletion *rdDone = observe(cbR);
        [cbR commit];
        await(cbR, rdDone, "sparse readback completion");

        const uint8_t *px = (const uint8_t *)sparseRead.contents;
        const uint8_t expR = (uint8_t)(((args.seed * 7u + 19u) & 0xFFu));
        const uint8_t expG = (uint8_t)(((args.seed * 13u + 41u) & 0xFFu));
        const uint8_t expB = (uint8_t)(((args.seed * 29u + 73u) & 0xFFu));
        if (abs((int)px[0] - (int)expR) > 1 || abs((int)px[1] - (int)expG) > 1 ||
            abs((int)px[2] - (int)expB) > 1 || px[3] != 255u) {
            fprintf(stderr,
                    "FENCE_EXECUTION_FAIL sparse_completion iter=%lu actual=(%u,%u,%u,%u) expected=(%u,%u,%u,255)\n",
                    (unsigned long)iter, px[0], px[1], px[2], px[3], expR, expG, expB);
            _exit(1);
        }
    }

    /* Part B: RDNA4MTL4Tensor completion-tracking stress (24 rapid async iterations, macOS 26+). */
    NSUInteger tensorItersDone = 0;
    NSUInteger tensorInFlightHits = 0;
#if defined(__MAC_26_0)
    if (@available(macOS 26.0, *)) {
        if ([device respondsToSelector:@selector(newMTL4CommandQueue)] &&
            [device respondsToSelector:@selector(newTensorWithDescriptor:error:)]) {
            enum { elemCount = 256u };
            const NSInteger shape[2] = { 64, 4 };
            const NSInteger zero2[2] = { 0, 0 };
            const NSInteger hostSteps[2] = { 1, 64 };
            MTLTensorExtents *eZero = [[MTLTensorExtents alloc] initWithRank:2 values:zero2];
            MTLTensorExtents *eShape = [[MTLTensorExtents alloc] initWithRank:2 values:shape];
            MTLTensorExtents *eHost = [[MTLTensorExtents alloc] initWithRank:2 values:hostSteps];

            MTLTensorDescriptor *tdesc = [MTLTensorDescriptor new];
            tdesc.usage = MTLTensorUsageCompute;
            tdesc.dataType = MTLTensorDataTypeUInt32;
            tdesc.dimensions = eShape;
            tdesc.storageMode = MTLStorageModeShared;

            id<MTLBuffer> backingBuf = [device newBufferWithLength:elemCount * sizeof(uint32_t)
                                                           options:MTLResourceStorageModeShared];
            id<MTLTensor> bufTensor = [backingBuf newTensorWithDescriptor:tdesc offset:0 error:&error];
            require(bufTensor != nil && !error, "buffer-backed MTL4 tensor creation");
            id<MTLTensor> standaloneTensor = [device newTensorWithDescriptor:tdesc error:&error];
            require(standaloneTensor != nil && !error, "standalone MTL4 tensor creation");

            require(spiUnfilteredOptions(bufTensor) == (NSUInteger)bufTensor.resourceOptions,
                    "bufTensor unfilteredResourceOptions mismatch");
            require(spiUnfilteredOptions(standaloneTensor) == (NSUInteger)standaloneTensor.resourceOptions,
                    "standaloneTensor unfilteredResourceOptions mismatch");

            id<MTL4CommandQueue> q4 = [device newMTL4CommandQueue];
            id<MTL4CommandAllocator> alloc4 = [device newCommandAllocator];
            id<MTL4CommandBuffer> cb4 = [device newCommandBuffer];
            require(q4 && alloc4 && cb4, "MTL4 command queue/allocator/buffer");

            typedef struct { uint32_t seed; uint32_t loops; } HeavyArgs;
            uint32_t hostOut[elemCount];
            const NSUInteger tensorIters = 24;
            for (NSUInteger iter = 0; iter < tensorIters; ++iter) {
                const uint32_t seed = (uint32_t)(0x20000u + iter * 1024u);
                const HeavyArgs hargs = { seed, 4096u };

                id<MTLCommandBuffer> cbFill = [q1 commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cbFill computeCommandEncoder];
                [ce setComputePipelineState:heavyBufPso];
                [ce setBuffer:backingBuf offset:0 atIndex:0];
                [ce setBytes:&hargs length:sizeof(hargs) atIndex:1];
                [ce dispatchThreads:MTLSizeMake(elemCount, 1, 1)
              threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [ce endEncoding];

                require(!spiIsComplete(bufTensor) && !spiIsWriteComplete(bufTensor),
                        "bufTensor must report incomplete while uncommitted");
                [cbFill commit];
                if (!spiIsComplete(bufTensor)) tensorInFlightHits++;
                spiWaitUntilComplete(bufTensor);
                require(spiIsComplete(bufTensor) && spiIsWriteComplete(bufTensor),
                        "bufTensor must report complete after waitUntilComplete");

                [alloc4 reset];
                [cb4 beginCommandBufferWithAllocator:alloc4];
                id<MTL4ComputeCommandEncoder> enc4 = [cb4 computeCommandEncoder];
                [enc4 copyFromTensor:bufTensor sourceOrigin:eZero sourceDimensions:eShape
                            toTensor:standaloneTensor destinationOrigin:eZero destinationDimensions:eShape];
                [enc4 endEncoding];
                [cb4 endCommandBuffer];

                require(!spiIsComplete(standaloneTensor) && !spiIsWriteComplete(standaloneTensor),
                        "standaloneTensor must report incomplete before MTL4 commit");
                id<MTL4CommandBuffer> list[1] = { cb4 };
                [q4 commit:list count:1];
                if (!spiIsComplete(standaloneTensor)) tensorInFlightHits++;
                spiWaitUntilComplete(standaloneTensor);
                require(spiIsComplete(standaloneTensor) && spiIsWriteComplete(standaloneTensor),
                        "standaloneTensor must report complete after waitUntilComplete");

                memset(hostOut, 0, sizeof(hostOut));
                [standaloneTensor getBytes:hostOut strides:eHost fromSliceOrigin:eZero sliceDimensions:eShape];
                for (NSUInteger i = 0; i < elemCount; ++i) {
                    const uint32_t exp = seed + (uint32_t)i;
                    if (hostOut[i] != exp) {
                        fprintf(stderr,
                                "FENCE_EXECUTION_FAIL mtl4_tensor_completion iter=%lu idx=%lu actual=0x%08x expected=0x%08x\n",
                                (unsigned long)iter, (unsigned long)i, hostOut[i], exp);
                        _exit(1);
                    }
                }
                tensorItersDone++;
            }
        }
    }
#endif
    printf("FENCE_EXECUTION_CASE_PASS sparse_and_mtl4_tensor_completion sparse_iters=%lu sparse_inflight=%lu tensor_iters=%lu tensor_inflight=%lu\n",
           (unsigned long)sparseIters, (unsigned long)sparseInFlightHits,
           (unsigned long)tensorItersDone, (unsigned long)tensorInFlightHits);
}

static void spiContractVerification(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    /* 1. Placement MTLHeap doesAliasAnyResources:count: / doesAliasAllResources:count: */
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.type = MTLHeapTypePlacement;
    hd.storageMode = MTLStorageModePrivate;
    hd.size = 1024u * 1024u;
    id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
    require(heap != nil, "SPI placement heap allocation");

    id<MTLBuffer> bufA = [heap newBufferWithLength:4096u options:MTLResourceStorageModePrivate offset:0u];
    id<MTLBuffer> bufOverlap = [heap newBufferWithLength:4096u options:MTLResourceStorageModePrivate offset:2048u];
    id<MTLBuffer> bufDisjoint = [heap newBufferWithLength:4096u options:MTLResourceStorageModePrivate offset:65536u];
    require(bufA && bufOverlap && bufDisjoint, "SPI placement heap buffers");

    const id __unsafe_unretained mixed[2] = { bufDisjoint, bufOverlap };
    const id __unsafe_unretained allOv[2] = { bufA, bufOverlap };
    const id __unsafe_unretained onlyDisj[1] = { bufDisjoint };
    require(spiDoesAliasAny(bufA, mixed, 2u) == YES, "buffer doesAliasAnyResources overlapping");
    require(spiDoesAliasAll(bufA, allOv, 2u) == YES, "buffer doesAliasAllResources overlapping");
    require(spiDoesAliasAll(bufA, mixed, 2u) == NO, "buffer doesAliasAllResources mixed");
    require(spiDoesAliasAny(bufA, onlyDisj, 1u) == NO, "buffer doesAliasAnyResources disjoint");
    require(spiDoesAliasAll(bufA, onlyDisj, 0u) == NO, "buffer doesAliasAllResources count=0");

    MTLTextureDescriptor *ptd =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:64 height:64 mipmapped:NO];
    ptd.storageMode = MTLStorageModePrivate;
    ptd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    MTLSizeAndAlign tsa = [device heapTextureSizeAndAlignWithDescriptor:ptd];
    NSUInteger texOff0 = 131072u;
    if (tsa.align > 1u && (texOff0 % tsa.align) != 0u) {
        texOff0 = ((texOff0 + tsa.align - 1u) / tsa.align) * tsa.align;
    }
    NSUInteger texOffDisj = texOff0 + tsa.size + 65536u;
    if (tsa.align > 1u && (texOffDisj % tsa.align) != 0u) {
        texOffDisj = ((texOffDisj + tsa.align - 1u) / tsa.align) * tsa.align;
    }
    id<MTLTexture> texA = [heap newTextureWithDescriptor:ptd offset:texOff0];
    id<MTLTexture> texOverlap = [heap newTextureWithDescriptor:ptd offset:texOff0];
    id<MTLTexture> texDisjoint = [heap newTextureWithDescriptor:ptd offset:texOffDisj];
    require(texA && texOverlap && texDisjoint, "SPI placement heap textures");

    const id __unsafe_unretained texMixed[2] = { texDisjoint, texOverlap };
    const id __unsafe_unretained texAllOv[2] = { texA, texOverlap };
    const id __unsafe_unretained texOnlyDisj[1] = { texDisjoint };
    require(spiDoesAliasAny(texA, texMixed, 2u) == YES, "texture doesAliasAnyResources overlapping");
    require(spiDoesAliasAll(texA, texAllOv, 2u) == YES, "texture doesAliasAllResources overlapping");
    require(spiDoesAliasAll(texA, texMixed, 2u) == NO, "texture doesAliasAllResources mixed");
    require(spiDoesAliasAny(texA, texOnlyDisj, 1u) == NO, "texture doesAliasAnyResources disjoint");

    /* 2. unfilteredResourceOptions == resourceOptions across Private/Managed/Shared */
    const MTLResourceOptions modes[3] = {
        MTLResourceStorageModePrivate,
        MTLResourceStorageModeManaged,
        MTLResourceStorageModeShared,
    };
    const MTLStorageMode texModes[3] = {
        MTLStorageModePrivate,
        MTLStorageModeManaged,
        MTLStorageModeShared,
    };
    for (int i = 0; i < 3; ++i) {
        id<MTLBuffer> b = [device newBufferWithLength:1024u options:modes[i]];
        require(b != nil, "SPI buffer options alloc");
        require(spiUnfilteredOptions(b) == (NSUInteger)b.resourceOptions,
                "buffer unfilteredResourceOptions != resourceOptions");

        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:16 height:16 mipmapped:(i == 0)];
        td.storageMode = texModes[i];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [device newTextureWithDescriptor:td];
        require(t != nil, "SPI texture options alloc");
        require(spiUnfilteredOptions(t) == (NSUInteger)t.resourceOptions,
                "texture unfilteredResourceOptions != resourceOptions");
        if ([t respondsToSelector:sel_registerName("canGenerateMipmapLevels")]) {
            BOOL canMip = ((BOOL (*)(id, SEL))objc_msgSend)(t, sel_registerName("canGenerateMipmapLevels"));
            /* A backend may report mip generation for a mipmapped color texture, never without mips. */
            require(!canMip || t.mipmapLevelCount > 1u, "single-level texture reports canGenerateMipmapLevels");
        }
    }

    /* 3. RDNA4Texture::didModifyData GFX12 CPU->GPU coherency (buffer-backed + Managed). */
    enum { w = 64, h = 4, bpr = 256, imgBytes = bpr * h };
    id<MTLBuffer> linBuf = [device newBufferWithLength:imgBytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> readback = [device newBufferWithLength:imgBytes options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *ltd =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:w height:h mipmapped:NO];
    ltd.storageMode = MTLStorageModeShared;
    ltd.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> linTex = [linBuf newTextureWithDescriptor:ltd offset:0 bytesPerRow:bpr];
    require(linBuf && readback && linTex, "SPI didModifyData linear texture setup");

    uint32_t *linPtr = (uint32_t *)linBuf.contents;
    for (NSUInteger i = 0; i < w * h; ++i) linPtr[i] = 0x11223344u;
    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:linTex sourceSlice:0 sourceLevel:0
               sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                   toBuffer:readback destinationOffset:0 destinationBytesPerRow:bpr
    destinationBytesPerImage:imgBytes];
        [be endEncoding];
        FenceExecutionCompletion *c = observe(cb);
        [cb commit];
        await(cb, c, "didModifyData linear pass1");
        const uint32_t *rb = (const uint32_t *)readback.contents;
        for (NSUInteger i = 0; i < w * h; ++i) require(rb[i] == 0x11223344u, "didModifyData linear pass1 pixel");
    }

    for (NSUInteger i = 0; i < w * h; ++i) linPtr[i] = 0xAABBCCDDu;
    if ([linTex respondsToSelector:sel_registerName("didModifyData")]) {
        ((void (*)(id, SEL))objc_msgSend)(linTex, sel_registerName("didModifyData"));
    }
    {
        memset(readback.contents, 0x00, imgBytes);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:linTex sourceSlice:0 sourceLevel:0
               sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                   toBuffer:readback destinationOffset:0 destinationBytesPerRow:bpr
    destinationBytesPerImage:imgBytes];
        [be endEncoding];
        FenceExecutionCompletion *c = observe(cb);
        [cb commit];
        await(cb, c, "didModifyData linear pass2");
        const uint32_t *rb = (const uint32_t *)readback.contents;
        for (NSUInteger i = 0; i < w * h; ++i) require(rb[i] == 0xAABBCCDDu, "didModifyData linear pass2 pixel");
    }

    MTLTextureDescriptor *mtd =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:w height:h mipmapped:NO];
    mtd.storageMode = MTLStorageModeManaged;
    mtd.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> mgdTex = [device newTextureWithDescriptor:mtd];
    require(mgdTex != nil, "SPI didModifyData managed texture setup");
    uint32_t mgdHost[w * h];
    for (NSUInteger i = 0; i < w * h; ++i) mgdHost[i] = 0x55AA33CCu;
    [mgdTex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:mgdHost bytesPerRow:bpr];
    if ([mgdTex respondsToSelector:sel_registerName("didModifyData")]) {
        ((void (*)(id, SEL))objc_msgSend)(mgdTex, sel_registerName("didModifyData"));
    }
    {
        memset(readback.contents, 0x00, imgBytes);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:mgdTex sourceSlice:0 sourceLevel:0
               sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                   toBuffer:readback destinationOffset:0 destinationBytesPerRow:bpr
    destinationBytesPerImage:imgBytes];
        [be endEncoding];
        FenceExecutionCompletion *c = observe(cb);
        [cb commit];
        await(cb, c, "didModifyData managed pass");
        const uint32_t *rb = (const uint32_t *)readback.contents;
        for (NSUInteger i = 0; i < w * h; ++i) require(rb[i] == 0x55AA33CCu, "didModifyData managed pixel");
    }

    printf("FENCE_EXECUTION_CASE_PASS spi_contract_verification alias_heap=ok unfiltered_opts=ok did_modify_data=ok can_gen_mips=NO\n");
}

static void commandBufferStatusLifecycle(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    (void)device;
    id<MTLCommandBuffer> cbEnq = [queue commandBuffer];
    require(cbEnq != nil, "lifecycle commandBuffer");
    require(cbEnq.status == MTLCommandBufferStatusNotEnqueued,
            "fresh commandBuffer must start in NotEnqueued");
    [cbEnq enqueue];
    require(cbEnq.status == MTLCommandBufferStatusEnqueued,
            "enqueue must transition NotEnqueued -> Enqueued");
    FenceExecutionCompletion *cEnq = observe(cbEnq);
    [cbEnq commit];
    await(cbEnq, cEnq, "enqueued lifecycle commit");
    require(cbEnq.status == MTLCommandBufferStatusCompleted,
            "enqueued commandBuffer completed");

    id<MTLCommandBuffer> cbDirect = [queue commandBufferWithUnretainedReferences];
    require(cbDirect != nil, "lifecycle unretained commandBuffer");
    require(cbDirect.status == MTLCommandBufferStatusNotEnqueued,
            "fresh unretained commandBuffer must start in NotEnqueued");
    FenceExecutionCompletion *cDir = observe(cbDirect);
    [cbDirect commit];
    await(cbDirect, cDir, "direct NotEnqueued -> Committed lifecycle");
    require(cbDirect.status == MTLCommandBufferStatusCompleted,
            "direct commandBuffer completed");
    printf("FENCE_EXECUTION_CASE_PASS command_buffer_status_lifecycle not_enqueued=0 enqueued=1 direct_commit=ok\n");
}

static void errorOutParamClearedOnSuccess(id<MTLDevice> device, id<MTLLibrary> library) {
    /* Pass an __autoreleasing NSError* pre-seeded with a non-NSError tagged/constant NSString
     * so ARC does not insert a zero-initialized writeback temporary — matching MRC/C++ callers
     * (such as Adobe Premiere Pro) that pass uninitialized stack slots for &error and check
     * `if (error != nil)` even when the returned Metal object is non-nil. */
    id poisonObj = [NSString stringWithUTF8String:"poison"];
    require(poisonObj != nil, "poison string sentinel");

    /* 1. Compute pipeline: descriptor+options+reflection (cold & cache hit) and function form */
    id<MTLFunction> computeFn = [library newFunctionWithName:@"fence_increment"];
    require(computeFn != nil, "error-clear compute function");
    MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
    cd.computeFunction = computeFn;
    for (int pass = 0; pass < 2; ++pass) {
        NSError * __autoreleasing err = (NSError *)poisonObj;
        id<MTLComputePipelineState> cps =
            [device newComputePipelineStateWithDescriptor:cd options:0 reflection:NULL error:&err];
        require(cps != nil && err == nil,
                pass == 0 ? "compute descriptor cold must clear *error on success"
                          : "compute descriptor cache hit must clear *error on success");
    }
    {
        NSError * __autoreleasing err = (NSError *)poisonObj;
        id<MTLComputePipelineState> cps =
            [device newComputePipelineStateWithFunction:computeFn error:&err];
        require(cps != nil && err == nil, "compute function must clear *error on success");
    }

    /* 2. Render pipeline */
    {
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        rd.vertexFunction = [library newFunctionWithName:@"fence_fullscreen_vs"];
        rd.fragmentFunction = [library newFunctionWithName:@"fence_solid_fs"];
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        NSError * __autoreleasing err = (NSError *)poisonObj;
        id<MTLRenderPipelineState> rps =
            [device newRenderPipelineStateWithDescriptor:rd error:&err];
        require(rps != nil && err == nil, "render descriptor must clear *error on success");
    }

    /* 3. Library compilation (cold & memory/disk cache hit) */
    NSString *msl = @"#include <metal_stdlib>\nusing namespace metal;\n"
                     "kernel void garnet_err_clear_k(device uint *p [[buffer(0)]]) { p[0] = 1u; }\n";
    for (int pass = 0; pass < 2; ++pass) {
        NSError * __autoreleasing err = (NSError *)poisonObj;
        id<MTLLibrary> lib = [device newLibraryWithSource:msl options:nil error:&err];
        require(lib != nil && err == nil,
                pass == 0 ? "library source cold must clear *error on success"
                          : "library source cache hit must clear *error on success");
    }

    /* 4. Binary archive creation & addComputePipelineFunctions */
    {
        MTLBinaryArchiveDescriptor *bad = [MTLBinaryArchiveDescriptor new];
        NSError * __autoreleasing err = (NSError *)poisonObj;
        id<MTLBinaryArchive> ba = [device newBinaryArchiveWithDescriptor:bad error:&err];
        require(ba != nil && err == nil, "binary archive init must clear *error on success");
        err = (NSError *)poisonObj;
        BOOL added = [ba addComputePipelineFunctionsWithDescriptor:cd error:&err];
        require(added && err == nil, "binary archive addCompute must clear *error on success");
    }

    /* 5. Residency set */
    if (@available(macOS 15.0, *)) {
        if ([device respondsToSelector:@selector(newResidencySetWithDescriptor:error:)]) {
            MTLResidencySetDescriptor *rsd = [MTLResidencySetDescriptor new];
            rsd.initialCapacity = 4;
            NSError * __autoreleasing err = (NSError *)poisonObj;
            id<MTLResidencySet> rs = [device newResidencySetWithDescriptor:rsd error:&err];
            require(rs != nil && err == nil, "residency set must clear *error on success");
        }
    }

    printf("FENCE_EXECUTION_CASE_PASS error_out_param_cleared compute=ok render=ok library=ok archive=ok residency=ok\n");
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc < 3 || argc > 4 || (argc == 4 && strcmp(argv[3], "--stress-only") != 0)) {
            fprintf(stderr, "Usage: test-fence-execution BUNDLE|--reference a|b [--stress-only]\n");
            return 2;
        }
        const BOOL stressOnly = (argc == 4 && strcmp(argv[3], "--stress-only") == 0);
        setvbuf(stdout, NULL, _IONBF, 0);
        if (strcmp(argv[2], "a") && strcmp(argv[2], "b")) return 2;
        id<MTLDevice> device = nil;
        if (!strcmp(argv[1], "--reference")) {
            unsetenv("RDNA4M_IOS_PATH");
            device = MTLCreateSystemDefaultDevice();
        } else {
            if (!strcmp(argv[2], "b")) setenv("RDNA4M_IOS_PATH", "b", 1);
            else unsetenv("RDNA4M_IOS_PATH");
            setenv("RDNA4M_ALLOW", "1", 1);
            setenv("RADV_DARWIN_MOCK", "0", 1);
            NSError *error = nil;
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            require([bundle loadAndReturnError:&error], "bundle loading");
            device = [[objc_getClass("GarnetDevice") alloc] init];
        }
        require(device != nil, "device creation");
        id<MTLCommandQueue> q1 = [device newCommandQueue];
        id<MTLCommandQueue> q2 = [device newCommandQueue];
        id<MTLCommandQueue> q3 = [device newCommandQueue];
        require(q1 && q2 && q3, "command queues");
        id<MTLLibrary> library = executionLibrary(device);
        if (!stressOnly) {
            renderToBlit(device, q1, library);
            clearOnlyProducer(device, q1, q2, q2);
            freshFenceWaitNoUpdate(device, q1);
            blitComputeBlit(device, q1, library);
            crossCommandBuffer(device, q1, q2);
            iosurfaceFence(device, q1, q2);
        }
        multiQueueFenceStress(device, q1, q2, q3, library);
        sparseAndMtl4TensorCompletionStress(device, q1, q2, library);
        spiContractVerification(device, q1);
        commandBufferStatusLifecycle(device, q1);
        errorOutParamClearedOnSuccess(device, library);
        printf("FENCE_EXECUTION_PASS real GPU data dependencies path=%s\n", argv[2]);
        _exit(0);
    }
}
