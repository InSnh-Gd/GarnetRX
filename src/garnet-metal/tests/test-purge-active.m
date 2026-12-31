/* Purging a resource the GPU is using must not fault or lose later contents, and the accelerator's
 * memory counters must follow allocations once. */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#define CHECK(x, msg) do { if (!(x)) { printf("FAIL %s: %s\n", msg, #x); exit(1); } } while (0)

enum { kSide = 1024, kBytes = kSide * kSide * 4 };

static NSString *const kSource = @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "kernel void work(texture2d<uint, access::read_write> t [[texture(0)]], device uint *b [[buffer(0)]],\n"
    "                 constant uint &n [[buffer(1)]], uint2 p [[thread_position_in_grid]]) {\n"
    "  uint v = t.read(p).x + b[p.y * 1024 + p.x];\n"
    "  for (uint i = 0; i < n; ++i) v = v * 1664525u + 1013904223u;\n"
    "  t.write(uint4(v), p); b[p.y * 1024 + p.x] = v; }\n"
    "kernel void fill(texture2d<uint, access::write> t [[texture(0)]], device uint *b [[buffer(0)]],\n"
    "                 constant uint &s [[buffer(1)]], uint2 p [[thread_position_in_grid]]) {\n"
    "  uint v = (p.y * 1024 + p.x) ^ s; t.write(uint4(v), p); b[p.y * 1024 + p.x] = v; }\n";

static id<MTLCommandBuffer> run(id<MTLCommandQueue> q, id<MTLComputePipelineState> p, id<MTLTexture> t,
                                id<MTLBuffer> b, uint32_t arg) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:p];
    [e setTexture:t atIndex:0];
    [e setBuffer:b offset:0 atIndex:0];
    [e setBytes:&arg length:4 atIndex:1];
    [e dispatchThreads:MTLSizeMake(kSide, kSide, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [e endEncoding];
    [cb commit];
    return cb;
}

static uint64_t counter(NSString *key) {
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("GarnetAccelerator"));
    CFTypeRef d = s ? IORegistryEntryCreateCFProperty(s, CFSTR("PerformanceStatistics"), NULL, 0) : NULL;
    if (s) IOObjectRelease(s);
    return [((__bridge_transfer NSDictionary *)d)[key] unsignedLongLongValue];
}

static void accounting(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    const uint64_t size = 1ull << 30;
    const uint64_t before = counter(@"vramUsedBytes"), sysBefore = counter(@"inUseSysMemoryBytes");
    const uint64_t appBefore = dev.currentAllocatedSize;
    uint64_t during = 0, sysDuring = 0, appDuring = 0;
    @autoreleasepool {
        id<MTLBuffer> b = [dev newBufferWithLength:size options:MTLResourceStorageModePrivate];
        CHECK(b, "1 GiB private buffer");
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e fillBuffer:b range:NSMakeRange(0, size) value:1];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        CHECK(!cb.error, "fill of the private buffer");
        during = counter(@"vramUsedBytes"); sysDuring = counter(@"inUseSysMemoryBytes");
        appDuring = dev.currentAllocatedSize;
    }
    uint64_t after = 0;
    for (int i = 0; i < 50; ++i) {
        after = counter(@"vramUsedBytes");
        if (after < before + size / 4) break;
        usleep(100000);
    }
    printf("1 GiB private: vram %+lld MiB, system %+lld MiB, app %+lld MiB; after release vram %+lld MiB\n",
           (long long)(during - before) >> 20, (long long)(sysDuring - sysBefore) >> 20,
           (long long)(appDuring - appBefore) >> 20, (long long)(after - before) >> 20);
    /* Other programs allocate too, so allow an eighth. */
    CHECK(during - before > size - size / 8 && during - before < size + size / 8, "VRAM counted once");
    CHECK(appDuring - appBefore >= size && appDuring - appBefore < size + size / 8, "app size counted once");
    CHECK(after < before + size / 8, "VRAM returned");
}

int main(int argc, char **argv) { @autoreleasepool {
    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(argc > 1 && [[NSBundle bundleWithPath:@(argv[1])] load], "bundle");
    id<MTLDevice> dev = [[NSClassFromString(@"GarnetDevice") alloc] init];
    if ([(id)dev respondsToSelector:sel_registerName("initLimits")])
        ((void (*)(id, SEL))objc_msgSend)(dev, sel_registerName("initLimits"));
    CHECK(dev, "device");
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&err];
    if (!lib) { printf("FAIL library: %s\n", err.localizedDescription.UTF8String); return 1; }
    id<MTLComputePipelineState> work = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"work"] error:&err];
    id<MTLComputePipelineState> fill = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill"] error:&err];
    CHECK(work && fill, "pipelines");
    id<MTLCommandQueue> q = [dev newCommandQueue];
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @(kSide), (id)kIOSurfaceHeight: @(kSide), (id)kIOSurfaceBytesPerElement: @4,
        (id)kIOSurfaceBytesPerRow: @(kSide * 4), (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint
                                                                                 width:kSide height:kSide mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d iosurface:surf plane:0];
    id<MTLBuffer> b = [dev newBufferWithLength:kBytes options:MTLResourceStorageModeShared];
    CHECK(surf && t && b, "resources");
    unsigned refused = 0, busy = 0;
    const uint32_t states[] = { kIOSurfacePurgeableVolatile, kIOSurfacePurgeableEmpty };
    for (uint32_t round = 0; round < 60; ++round) @autoreleasepool {
        id<MTLCommandBuffer> cb = run(q, work, t, b, 20000);
        while (cb.status < MTLCommandBufferStatusScheduled) usleep(50);
        uint32_t old = 0;
        if (IOSurfaceSetPurgeable(surf, states[round & 1], &old) != kIOReturnSuccess) ++refused;
        [b setPurgeableState:round & 1 ? MTLPurgeableStateEmpty : MTLPurgeableStateVolatile];
        if (cb.status != MTLCommandBufferStatusCompleted) ++busy;
        [cb waitUntilCompleted];
        CHECK(!cb.error, "work on a purged resource");
        (void)IOSurfaceSetPurgeable(surf, kIOSurfacePurgeableNonVolatile, &old);
        [b setPurgeableState:MTLPurgeableStateNonVolatile];
        CHECK([b setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateNonVolatile, "buffer state");
        const uint32_t seed = round * 2654435761u;
        cb = run(q, fill, t, b, seed);
        [cb waitUntilCompleted];
        CHECK(!cb.error, "refill");
        CHECK(IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess, "lock");
        const uint8_t *base = IOSurfaceGetBaseAddress(surf);
        const size_t stride = IOSurfaceGetBytesPerRow(surf);
        const uint32_t *flat = b.contents;
        for (uint32_t i = 0; i < kSide * kSide; ++i) {
            const uint32_t want = i ^ seed, s = ((const uint32_t *)(base + i / kSide * stride))[i % kSide];
            if (s != want || flat[i] != want) {
                printf("FAIL round %u pixel %u: surface %08x buffer %08x want %08x\n", round, i, s, flat[i], want);
                return 1;
            }
        }
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    }
    printf("purge while the GPU works: %u of 60 rounds were busy, %u refused\n", busy, refused);
    CHECK(busy > 30, "the GPU was busy during the purge");
    accounting(dev, q);
    printf("PASS\n");
    return 0;
} }
