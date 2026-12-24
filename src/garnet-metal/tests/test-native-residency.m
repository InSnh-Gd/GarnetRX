// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <unistd.h>

@interface NSObject (NativeResidencyTest)
+ (id)createDefaultDeviceWithError:(NSError **)error;
- (NSError *)error;
@end

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

/* A Metal 4 commit returns before the GPU has run the work. */
API_AVAILABLE(macos(26.0))
static void run_and_wait(id<MTL4CommandQueue> queue, const id<MTL4CommandBuffer> *batch) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    MTL4CommitOptions *options = [MTL4CommitOptions new];
    [options addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        (void)feedback;
        dispatch_semaphore_signal(done);
    }];
    [queue commit:batch count:1 options:options];
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
}

static int run(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    CHECK([device respondsToSelector:@selector(newResidencySetWithDescriptor:error:)]);
    NSError *err = nil;
    MTLResidencySetDescriptor *desc = [MTLResidencySetDescriptor new];
    desc.label = @"batch";
    desc.initialCapacity = 2;
    id<MTLResidencySet> set = [device newResidencySetWithDescriptor:desc error:&err];
    CHECK(set && !err && set.device == device && [set.label isEqual:@"batch"]);
    CHECK(!set.allocationCount && !set.allocatedSize);
    id<MTLBuffer> a = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    CHECK(a.contents && b.contents);
    const NSUInteger pitch = 256, offset = 256, w = 17, h = 9;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:w height:h mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> tex = [device newTextureWithDescriptor:td];
    CHECK(tex);
    id<MTLAllocation> list[] = {a, b, tex, a};
    [set addAllocations:list count:4];
    CHECK(set.allocationCount == 3 && [set containsAllocation:a] && set.allAllocations.count == 3);
    CHECK(!set.allocatedSize);
    [set commit];
    uint64_t bytes = set.allocatedSize;
    CHECK(bytes == a.allocatedSize + b.allocatedSize + tex.allocatedSize);
    [set requestResidency];
    [set removeAllocations:list count:2];
    CHECK(set.allocationCount == 1 && ![set containsAllocation:a] && set.allocatedSize == bytes);
    [set addAllocation:b];
    [set addAllocation:a];
    [set commit];
    [set endResidency];
    __weak id<MTLBuffer> weakBuffer;
    @autoreleasepool {
        id<MTLBuffer> temporary = [device newBufferWithLength:512 options:MTLResourceStorageModeShared];
        weakBuffer = temporary;
        [set addAllocation:temporary];
        [set commit];
        [set removeAllocation:temporary];
    }
    CHECK(weakBuffer && ![set containsAllocation:weakBuffer]);
    [set commit];
    CHECK(!weakBuffer && set.allocatedSize == bytes);
    puts("PASS residency pending membership, unique allocation count and committed lifetime");

    id<MTL4CommandQueue> q = [device newMTL4CommandQueue];
    id<MTL4CommandBuffer> cb = [device newCommandBuffer];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTLFence> fence = [device newFence];
    CHECK(q && cb && allocator && fence);
    id<MTLResidencySet> sets[] = {set};
    [q addResidencySets:sets count:1];
    memset(a.contents, 0, a.length);
    memset(b.contents, 0xcd, b.length);
    uint8_t *src = a.contents, *dst = b.contents;
    for (NSUInteger y=0; y<h; ++y)
        for (NSUInteger x=0; x<4*w; ++x) src[offset+y*pitch+x] = (uint8_t)(y*23+x);
    [cb beginCommandBufferWithAllocator:allocator];
    [cb useResidencySets:sets count:1];
    id<MTL4ComputeCommandEncoder> pre = [cb computeCommandEncoder];
    CHECK(pre);
    [pre copyFromBuffer:a sourceOffset:offset sourceBytesPerRow:pitch sourceBytesPerImage:pitch*h
             sourceSize:MTLSizeMake(w,h,1) toTexture:tex destinationSlice:0 destinationLevel:0
      destinationOrigin:MTLOriginMake(0,0,0)];
    [pre updateFence:fence afterEncoderStages:MTLStageBlit];
    [pre endEncoding];
    id<MTL4ComputeCommandEncoder> post = [cb computeCommandEncoder];
    CHECK(post);
    [post waitForFence:fence beforeEncoderStages:MTLStageBlit];
    [post copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
               sourceSize:MTLSizeMake(w,h,1) toBuffer:b destinationOffset:offset
   destinationBytesPerRow:pitch destinationBytesPerImage:pitch*h];
    [post endEncoding];
    [cb endCommandBuffer];
    id<MTL4CommandBuffer> batch[] = {cb};
    run_and_wait(q, batch);
    CHECK(![(id)cb error]);
    for (NSUInteger i=0; i<b.length; ++i) {
        BOOL copied = i >= offset && i < offset+h*pitch && (i-offset)%pitch < 4*w;
        CHECK(dst[i] == (copied ? src[i] : 0xcd));
    }
    puts("PASS Metal 4 texture upload, fence, readback and 4096 bytes including guards");
    [q removeResidencySets:sets count:1];
    [set removeAllAllocations];
    [set commit];
    CHECK(!set.allocatedSize && !set.allocationCount);
    BOOL rejected = NO;
    @try { [set addAllocation:(id)[NSObject new]]; }
    @catch (NSException *ex) { rejected = [ex.name isEqual:NSInvalidArgumentException]; }
    CHECK(rejected && !set.allocationCount);
    id<MTLBuffer> invalid = [device newBufferWithLength:512 options:MTLResourceStorageModeShared];
    [set addAllocation:invalid];
    [set commit];
    [invalid makeAliasable];
    [allocator reset];
    [cb beginCommandBufferWithAllocator:allocator];
    [cb useResidencySet:set];
    [cb endCommandBuffer];
    run_and_wait(q, batch);
    CHECK([(id)cb error] != nil);
    [allocator reset];
    [cb beginCommandBufferWithAllocator:allocator];
    [cb endCommandBuffer];
    run_and_wait(q, batch);
    CHECK(![(id)cb error]);
    puts("PASS invalid allocation and alias rejection, queue detach and command reuse");
    return 0;
}

int main(int argc, const char **argv) {
    if (argc != 2) return 2;
    alarm(60);
    @autoreleasepool {
        if (@available(macOS 26.0, *)) {
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            NSError *error = nil;
            CHECK([bundle loadAndReturnError:&error]);
            id<MTLDevice> device = [[bundle classNamed:@"GarnetDevice"] createDefaultDeviceWithError:&error];
            CHECK(device);
            return run(device);
        }
        return 77;
    }
}
