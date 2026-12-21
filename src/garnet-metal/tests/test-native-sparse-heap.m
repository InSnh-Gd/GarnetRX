// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "native_sparse_heap_cases.inc"

@interface NSObject (SparseProbe)
+ (id)createDefaultDeviceWithError:(NSError **)error;
- (BOOL)gmTransferPageAtLevel:(NSUInteger)level x:(NSUInteger)x y:(NSUInteger)y
                       buffer:(id<MTLBuffer>)buffer upload:(BOOL)upload;
@end

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#expr); return NO; } } while (0)

static BOOL change(id<MTLCommandQueue> queue, id<MTLTexture> tex, NSUInteger mip,
                   NSUInteger x, NSUInteger width, BOOL map, BOOL invalid) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLResourceStateCommandEncoder> enc = [cb resourceStateCommandEncoder];
    CHECK(enc);
    [enc updateTextureMapping:tex mode:map ? MTLSparseTextureMappingModeMap : MTLSparseTextureMappingModeUnmap
                      region:MTLRegionMake2D(x,0,width,1) mipLevel:mip slice:0];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (invalid) return cb.status == MTLCommandBufferStatusError && cb.error != nil;
    if (cb.error) NSLog(@"mapping failed %@", cb.error);
    return cb.status == MTLCommandBufferStatusCompleted && !cb.error;
}

static BOOL page_io(id tex, NSUInteger level, id<MTLBuffer> data, uint8_t value, BOOL upload) {
    memset(data.contents, upload ? value : (uint8_t)~value, data.length);
    CHECK([tex gmTransferPageAtLevel:level x:0 y:0 buffer:data upload:upload]);
    const uint8_t *p = data.contents;
    for (NSUInteger i = 0; i < data.length; ++i) CHECK(p[i] == value);
    return YES;
}

static BOOL run(id<MTLDevice> dev, MTLSparsePageSize size, NSUInteger bytes) {
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.type = MTLHeapTypeSparse;
    hd.sparsePageSize = size;
    hd.storageMode = MTLStorageModePrivate;
    hd.size = bytes * 4;
    id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
    CHECK(queue && heap && !heap.usedSize);
    MTLSize tile = [dev sparseTileSizeWithTextureType:MTLTextureType2D pixelFormat:MTLPixelFormatRGBA8Unorm
                                         sampleCount:1 sparsePageSize:size];
    CHECK(tile.width * tile.height * 4 == bytes);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                         width:tile.width*4 height:tile.height*4 mipmapped:YES];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    td.mipmapLevelCount = 5;
    id<MTLBuffer> data = [dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    CHECK(data.contents);
    @autoreleasepool {
        id<MTLTexture> a = [heap newTextureWithDescriptor:td];
        id<MTLTexture> b = [heap newTextureWithDescriptor:td];
        CHECK(a && b && a.isSparse && b.isSparse && a.heap == heap && a.firstMipmapInTail == 3);
        CHECK(a.tailSizeInBytes == bytes && !a.allocatedSize);
        CHECK(check_shared_heap(queue,heap,a,b,bytes));
        CHECK(change(queue,a,0,4,1,YES,YES));
        CHECK(change(queue,a,4,0,1,YES,YES));
        CHECK(!heap.usedSize);
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLResourceStateCommandEncoder> enc = [cb resourceStateCommandEncoder];
            MTLRegion regions[] = { MTLRegionMake2D(0,0,1,1), MTLRegionMake2D(0,0,1,1) };
            NSUInteger levels[] = {0,3}, slices[] = {0,0};
            [enc updateTextureMappings:a mode:MTLSparseTextureMappingModeMap regions:regions
                            mipLevels:levels slices:slices numRegions:2];
            [enc endEncoding];
            CHECK(!heap.usedSize);
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted && heap.usedSize == 2*bytes);
        }
        CHECK(change(queue,b,0,0,1,YES,NO));
        CHECK(change(queue,b,0,0,1,YES,NO));
        CHECK(heap.usedSize == 3*bytes && b.allocatedSize == bytes);
        CHECK(change(queue,b,0,1,2,YES,YES) && heap.usedSize == 3*bytes);
        CHECK(page_io(a,0,data,0x23,YES) && page_io(b,0,data,0xac,YES) && page_io(a,3,data,0x75,YES));
        CHECK(change(queue,b,0,0,1,YES,NO));
        CHECK(page_io(a,0,data,0x23,NO) && page_io(b,0,data,0xac,NO) && page_io(a,3,data,0x75,NO));
        CHECK(change(queue,a,0,0,1,NO,NO));
        CHECK(![(id)a gmTransferPageAtLevel:0 x:0 y:0 buffer:data upload:NO]);
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLResourceStateCommandEncoder> enc = [cb resourceStateCommandEncoder];
            CHECK([enc respondsToSelector:@selector(updateTextureMapping:mode:indirectBuffer:indirectBufferOffset:)]);
            struct { uint32_t pad, count; MTLMapIndirectArguments args[2]; } packet =
                {0, 2, {{1,0,0,1,1,1,0,0}, {0,0,0,1,1,1,0,0}}};
            id<MTLBuffer> indirect = [dev newBufferWithBytes:&packet length:sizeof(packet) options:0];
            [enc updateTextureMapping:b mode:MTLSparseTextureMappingModeMap indirectBuffer:indirect indirectBufferOffset:4];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted && heap.usedSize == 3*bytes);
            memset(data.contents, 0x91, bytes);
            CHECK([(id)b gmTransferPageAtLevel:0 x:1 y:0 buffer:data upload:NO]);
            for (NSUInteger i = 0; i < bytes; ++i) CHECK(((uint8_t *)data.contents)[i] == 0);
        }
        @autoreleasepool {
            uint32_t badCount = UINT32_MAX;
            id<MTLBuffer> truncated = [dev newBufferWithBytes:&badCount length:sizeof(badCount) options:0];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLResourceStateCommandEncoder> enc = [cb resourceStateCommandEncoder];
            [enc updateTextureMapping:b mode:MTLSparseTextureMappingModeUnmap indirectBuffer:truncated indirectBufferOffset:0];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusError && cb.error && heap.usedSize == 3*bytes);
        }
        CHECK(change(queue,b,0,1,2,YES,NO) && heap.usedSize == 4*bytes);
        CHECK(page_io(b,0,data,0xac,NO) && page_io(a,3,data,0x75,NO));
        CHECK(change(queue,a,3,0,1,NO,NO));
        CHECK(heap.usedSize == 3*bytes);
    }
    CHECK(!heap.usedSize && [heap maxAvailableSizeWithAlignment:bytes] == 4*bytes);
    printf("PASS %lu bytes: shared heap, tail, bounds, exhaustion, indirect, zero reuse, release and page readback\n",
           (unsigned long)bytes);
    return YES;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2 || ![[NSBundle bundleWithPath:@(argv[1])] load]) return 2;
        NSError *error = nil;
        id device = [NSClassFromString(@"GarnetDevice") createDefaultDeviceWithError:&error];
        if (!device) { NSLog(@"%@", error); return 2; }
        BOOL small = run(device, MTLSparsePageSize16, 16384);
        BOOL large = run(device, MTLSparsePageSize64, 65536);
        return small && large ? 0 : 1;
    }
}
