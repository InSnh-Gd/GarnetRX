// A resource stays usable after makeAliasable: Vision and MPS bind such heap buffers all the time.
// A mipmapped texture cannot be made from a buffer: Core Animation relies on getting nil.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static NSString *const kSource = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void copy(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) { out[i] = in[i] + 1; }\n";

static id<MTLComputePipelineState> pipeline(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    NSError *error = nil;
    id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&error];
    CHECK(p && !error);
    return p;
}

static void finish(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) printf("%s\n", cb.error.localizedDescription.UTF8String);
    CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error);
}

static void aliasable(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLComputePipelineState> copy) {
    enum { kCount = 4096 };
    const NSUInteger bytes = kCount * 4;
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.size = 1 << 20;
    hd.storageMode = MTLStorageModePrivate;
    hd.hazardTrackingMode = MTLHazardTrackingModeTracked;
    id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
    id<MTLBuffer> in = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    for (uint32_t i = 0; i < kCount; ++i) ((uint32_t *)in.contents)[i] = i * 7u;
    id<MTLBuffer> temp = [heap newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    CHECK(temp);
    [temp makeAliasable];
    CHECK(temp.isAliasable);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:copy];
    for (int pass = 0; pass < 2; ++pass) {
        [e setBuffer:pass ? temp : in offset:0 atIndex:0];
        [e setBuffer:pass ? out : temp offset:0 atIndex:1];
        [e dispatchThreads:MTLSizeMake(kCount, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    }
    [e endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:temp sourceOffset:0 toBuffer:in destinationOffset:0 size:bytes];
    [blit endEncoding];
    finish(cb);
    for (uint32_t i = 0; i < kCount; ++i) {
        CHECK(((uint32_t *)out.contents)[i] == i * 7u + 2u);
        CHECK(((uint32_t *)in.contents)[i] == i * 7u + 1u);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc > 1) CHECK([[NSBundle bundleWithPath:@(argv[1])] load]);
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        CHECK(dev);
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&error];
        CHECK(lib);
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        aliasable(dev, queue, pipeline(dev, lib, @"copy"));
        /* Core Animation fills the mip levels of a minified layer only after this returned nil. */
        id<MTLBuffer> pixels = [dev newBufferWithLength:448 * 108 options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:108 height:108 mipmapped:YES];
        CHECK(![pixels newTextureWithDescriptor:d offset:0 bytesPerRow:448]);
        d.mipmapLevelCount = 1;
        CHECK([pixels newTextureWithDescriptor:d offset:0 bytesPerRow:448]);
        puts("PASS");
    }
    return 0;
}
