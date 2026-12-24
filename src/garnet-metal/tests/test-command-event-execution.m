#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#include <stdatomic.h>
#include <unistd.h>

@interface NSObject (CompletionQueueFixture)
- (void)setCompletionQueue:(dispatch_queue_t)queue;
@end

enum { bytes = 1280, guard = 256, payload = 768 };

@interface EventCompletion : NSObject {
@public
    dispatch_semaphore_t done;
    _Atomic unsigned count;
    NSError *error;
    MTLCommandBufferStatus status;
}
@end
@implementation EventCompletion
@end

static void require(BOOL ok, const char *message) {
    if (!ok) { fprintf(stderr, "EVENT_EXECUTION_FAIL %s\n", message); _exit(1); }
}

static BOOL pattern(id<MTLBuffer> buffer, NSUInteger start, NSUInteger size, uint8_t value) {
    const uint8_t *p = buffer.contents;
    if (!p || start > buffer.length || size > buffer.length - start) return NO;
    for (NSUInteger i = start; i < start + size; i++) if (p[i] != value) return NO;
    return YES;
}

static EventCompletion *observe(id<MTLCommandBuffer> command) {
    require(command != nil, "command buffer creation");
    EventCompletion *completion = [EventCompletion new];
    completion->done = dispatch_semaphore_create(0);
    [command addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        completion->error = cb.error; completion->status = cb.status;
        atomic_fetch_add(&completion->count, 1);
        dispatch_semaphore_signal(completion->done);
    }];
    return completion;
}

static void await(EventCompletion *completion) {
    require(!dispatch_semaphore_wait(completion->done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)),
            "bounded command completion");
    if (completion->error) fprintf(stderr, "command error: %s\n", completion->error.description.UTF8String);
    require(atomic_load(&completion->count) == 1 && !completion->error &&
            completion->status == MTLCommandBufferStatusCompleted, "successful completion exactly once");
}

static void fill(id<MTLCommandBuffer> command, id<MTLBuffer> buffer, uint8_t value) {
    id<MTLBlitCommandEncoder> encoder = [command blitCommandEncoder];
    require(encoder != nil, "blit encoder creation");
    [encoder fillBuffer:buffer range:NSMakeRange(guard, payload) value:value];
    [encoder endEncoding];
}

static void copy(id<MTLCommandBuffer> command, id<MTLBuffer> src, id<MTLBuffer> dst) {
    id<MTLBlitCommandEncoder> encoder = [command blitCommandEncoder];
    require(encoder != nil, "copy encoder creation");
    [encoder copyFromBuffer:src sourceOffset:guard toBuffer:dst destinationOffset:guard size:payload];
    [encoder endEncoding];
}

static BOOL surfacePattern(IOSurfaceRef surface, uint8_t value) {
    require(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess, "surface read lock");
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    BOOL matches = base != NULL;
    for (NSUInteger i = 0; i < 2048 && matches; ++i) matches = base[i] == value;
    require(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess, "surface read unlock");
    return matches;
}

static void queuedSurfacePublication(id<MTLDevice> device) {
    NSDictionary *properties = @{ (id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @8,
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256,
        (id)kIOSurfaceAllocSize: @4096, (id)kIOSurfacePixelFormat: @0x42475241 };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(surface != NULL, "queued publication surface");
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:64 height:8 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    require(texture && [(id)queue respondsToSelector:@selector(setCompletionQueue:)], "queued publication resources");
    dispatch_queue_t retirement = dispatch_queue_create("garnet.test.retirement", DISPATCH_QUEUE_SERIAL);
    static char queueKey;
    dispatch_queue_set_specific(retirement, &queueKey, &queueKey, NULL);
    [(id)queue setCompletionQueue:retirement];

    id<MTLCommandBuffer> first = [queue commandBuffer], second = [queue commandBuffer];
    require(first && second, "queued publication command resources");
    __block unsigned visible = 0u;
    NSArray *commands = @[ first, second ];
    const uint8_t frames[] = {0x39, 0x9d};
    for (NSUInteger i = 0; i < 2; ++i) {
        id<MTLCommandBuffer> command = commands[i];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        const uint8_t pixel = frames[i];
        const double v = pixel / 255.0;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(v, v, v, v);
        id<MTLRenderCommandEncoder> encoder = [command renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, "queued publication clear encoder");
        [encoder endEncoding];
        [command addScheduledHandler:^(id<MTLCommandBuffer> cb) {
            [cb waitUntilScheduled];
            /* The two frames share one surface: the later one may already be there, an older one never. */
            if (surfacePattern(surface, pixel) || (i == 0 && surfacePattern(surface, 0x9d))) visible |= 1u << i;
        }];
    }
    dispatch_semaphore_t finishSecond = dispatch_semaphore_create(0);
    [second addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        (void)cb;
        require(dispatch_get_specific(&queueKey) == &queueKey, "completion handler queue");
        require(!dispatch_semaphore_wait(finishSecond, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)),
                "scheduled wait must return before completed handlers finish");
    }];
    EventCompletion *firstDone = observe(first), *secondDone = observe(second);
    id<MTLCommandBuffer> marker = [[device newCommandQueue] commandBuffer];
    id<MTLBuffer> sentinel = [device newBufferWithLength:guard + payload options:MTLResourceStorageModeShared];
    require(marker && sentinel.contents, "queued publication marker resources");
    fill(marker, sentinel, 0x21);
    // The marker retires on a different Metal queue after both graphics submissions execute.
    dispatch_suspend(retirement);
    [first commit];
    [second commit];
    [marker commit];
    [marker waitUntilCompleted];
    dispatch_semaphore_t handedOff = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [second waitUntilScheduled];
        dispatch_semaphore_signal(handedOff);
    });
    require(!dispatch_semaphore_wait(handedOff, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)),
            "IOSurface handoff blocked on client completion queue");
    if (!(visible & 2u) || !surfacePattern(surface, 0x9d)) {
        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
        fprintf(stderr, "handlers saw their frame: %x, surface holds %02x\n", visible,
                *(const uint8_t *)IOSurfaceGetBaseAddress(surface));
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    }
    require((visible & 2u) != 0u && surfacePattern(surface, 0x9d), "second handoff did not see its own frame");
    dispatch_resume(retirement);
    dispatch_semaphore_signal(finishSecond);
    require(marker.status == MTLCommandBufferStatusCompleted && pattern(sentinel, guard, payload, 0x21),
            "GPU executed the queued frames before CPU retirement");
    await(firstDone);
    await(secondDone);
    require((visible & 1u) != 0u, "first scheduled handler saw neither its own frame nor the later one");
    CFRelease(surface);
    puts("EVENT_EXECUTION_CASE_PASS iosurface_queued_publication");
}

static void surfacePublication(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    NSDictionary *properties = @{ (id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @8,
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256,
        (id)kIOSurfaceAllocSize: @4096, (id)kIOSurfacePixelFormat: @0x42475241 };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(surface != NULL, "publication surface creation");
    require(IOSurfaceLock(surface, 0, NULL) == kIOReturnSuccess, "publication surface initialization lock");
    memset(IOSurfaceGetBaseAddress(surface), 0x71, 2048);
    IOSurfaceUnlock(surface, 0, NULL);
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:64 height:8 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    id<MTLTexture> view = [texture newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
    id<MTLBuffer> source = [device newBufferWithLength:2048 options:MTLResourceStorageModeShared];
    id<MTLSharedEvent> event = [device newSharedEvent];
    require(view && source.contents && event, "publication resources");
    memset(source.contents, 0x53, 2048);

    id<MTLCommandBuffer> command = [queue commandBuffer];
    [command encodeSignalEvent:event value:1];
    [command encodeWaitForEvent:event value:2];
    id<MTLBlitCommandEncoder> encoder = [command blitCommandEncoder];
    require(encoder != nil, "publication blit encoder");
    [encoder copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:2048
                 sourceSize:MTLSizeMake(64, 8, 1) toTexture:view destinationSlice:0 destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
    [encoder endEncoding];
    dispatch_semaphore_t observed = dispatch_semaphore_create(0);
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] init];
    __block BOOL untouched = NO;
    [event notifyListener:listener atValue:1 block:^(id<MTLSharedEvent> shared, uint64_t value) {
        (void)value;
        untouched = surfacePattern(surface, 0x71);
        shared.signaledValue = 2;
        dispatch_semaphore_signal(observed);
    }];
    EventCompletion *done = observe(command);
    [command commit];
    require(!dispatch_semaphore_wait(observed, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)), "publication event notification");
    await(done);
    require(untouched, "early signal published a surface written only in a later segment");
    require(surfacePattern(surface, 0x53), "later view write was not published at completion");
    CFRelease(surface);
    puts("EVENT_EXECUTION_CASE_PASS iosurface_publication_at_segment_boundary");
}

static void surfaceHandshake(id<MTLDevice> device, id<MTLCommandQueue> queue, BOOL readAgain) {
    NSDictionary *properties = @{ (id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @8,
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256,
        (id)kIOSurfaceAllocSize: @4096, (id)kIOSurfacePixelFormat: @0x42475241 };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(surface != NULL, "IOSurface creation");
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:64 height:8 mipmapped:NO];
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
    id<MTLTexture> consumer = [device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
    id<MTLBuffer> src = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    require(texture && consumer && src.contents && dst.contents, "IOSurface handshake resources");
    memset(src.contents, 0x24, 4096); memset(dst.contents, 0x5e, 4096);
    id<MTLSharedEvent> event = [device newSharedEvent];
    require(event != nil, "IOSurface shared event");
    id<MTLBuffer> aliasBytes = nil;
    EventCompletion *aliasDone = nil;
    if (readAgain) {
        aliasBytes = [device newBufferWithLength:2048 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> other = [[device newCommandQueue] commandBuffer];
        [other encodeWaitForEvent:event value:2];
        /* First use on the consumer queue is beyond a second segment boundary. */
        [other encodeSignalEvent:[device newEvent] value:1];
        id<MTLBlitCommandEncoder> blit = [other blitCommandEncoder];
        require(aliasBytes.contents && blit, "cross-queue IOSurface consumer");
        [blit copyFromTexture:consumer sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
            sourceSize:MTLSizeMake(64, 8, 1) toBuffer:aliasBytes destinationOffset:0
            destinationBytesPerRow:256 destinationBytesPerImage:2048];
        [blit endEncoding];
        aliasDone = observe(other);
        [other commit];
    }
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc]
        initWithDispatchQueue:dispatch_queue_create("rdna4.event.surface", DISPATCH_QUEUE_SERIAL)];
    __block BOOL sawGPU = NO;
    [event notifyListener:listener atValue:1 block:^(id<MTLSharedEvent> shared, uint64_t value) {
        (void)value;
        require(IOSurfaceLock(surface, 0, NULL) == kIOReturnSuccess, "IOSurface CPU lock");
        uint8_t *base = IOSurfaceGetBaseAddress(surface);
        sawGPU = base != NULL;
        for (unsigned i = 0; i < 2048 && sawGPU; i++) if (base[i] != 0x24) sawGPU = NO;
        if (base) memset(base, 0x82, 2048);
        require(IOSurfaceUnlock(surface, 0, NULL) == kIOReturnSuccess, "IOSurface CPU unlock");
        shared.signaledValue = 2;
    }];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> encoder = [command blitCommandEncoder];
    require(encoder != nil, "IOSurface write encoder");
    [encoder copyFromBuffer:src sourceOffset:256 sourceBytesPerRow:256 sourceBytesPerImage:2048
        sourceSize:MTLSizeMake(64, 8, 1) toTexture:texture destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
    [encoder endEncoding];
    [command encodeSignalEvent:event value:1];
    [command encodeWaitForEvent:event value:2];
    if (readAgain) {
        encoder = [command blitCommandEncoder];
        require(encoder != nil, "IOSurface read encoder");
        [encoder copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
            sourceSize:MTLSizeMake(64, 8, 1) toBuffer:dst destinationOffset:256
            destinationBytesPerRow:256 destinationBytesPerImage:2048];
        [encoder endEncoding];
    }
    EventCompletion *done = observe(command);
    [command commit]; await(done);
    require(sawGPU, "IOSurface CPU notification sees writes at the signal position");
    if (readAgain) require(pattern(dst, 256, 2048, 0x82), "later segment uploads CPU changes to the same IOSurface");
    if (aliasDone) {
        await(aliasDone);
        require(pattern(aliasBytes, 0, 2048, 0x82), "consumer-first IOSurface alias sees the new frame");
    }
    require(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess, "final IOSurface CPU lock");
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    BOOL preserved = base != NULL;
    for (unsigned i = 0; i < 2048 && preserved; i++) if (base[i] != 0x82) preserved = NO;
    require(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess, "final IOSurface CPU unlock");
    require(preserved, "terminal completion preserves CPU changes after an early signal");
    require(pattern(dst, 0, 256, 0x5e) && pattern(dst, 2304, 1792, 0x5e), "IOSurface copy guards");
    CFRelease(surface);
    printf("EVENT_EXECUTION_CASE_PASS iosurface_cpu_handshake later_texture_use=%d guards\n", readAgain);
}

static void run(id<MTLDevice> device) {
    id<MTLCommandQueue> q1 = [device newCommandQueue], q2 = [device newCommandQueue];
    id<MTLBuffer> src = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> tail = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    require(q1 && q2 && src.contents && dst.contents && tail.contents, "shared resources");
    surfacePublication(device, q1);
    memset(src.contents, 0xa5, bytes); memset(dst.contents, 0x5a, bytes); memset(tail.contents, 0x6b, bytes);

    id<MTLSharedEvent> shared = [device newSharedEvent];
    require(shared != nil, "shared event creation");
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc]
        initWithDispatchQueue:dispatch_queue_create("rdna4.event.execution", DISPATCH_QUEUE_SERIAL)];
    __block BOOL hostSawGPU = NO;
    __block unsigned notifications = 0;
    [shared notifyListener:listener atValue:2 block:^(id<MTLSharedEvent> event, uint64_t value) {
        hostSawGPU = value >= 2 && pattern(src, guard, payload, 0x37);
        notifications++;
        memset((uint8_t *)src.contents + guard, 0x94, payload / 2);
        event.signaledValue = 3;
    }];
    id<MTLCommandBuffer> same = [q1 commandBuffer];
    fill(same, src, 0x37);
    [same encodeSignalEvent:shared value:2];
    [same encodeWaitForEvent:shared value:3];
    copy(same, src, dst);
    EventCompletion *sameDone = observe(same);
    [same commit]; await(sameDone);
    require(hostSawGPU && notifications == 1, "CPU notification sees prior GPU writes");
    require(pattern(dst, guard, payload / 2, 0x94) && pattern(dst, guard + payload / 2, payload / 2, 0x37),
            "GPU reads CPU writes after shared-event wake");
    puts("EVENT_EXECUTION_CASE_PASS shared_cpu_handshake order=signal_cpu_wait_copy");

    id<MTLEvent> plain = [device newEvent];
    id<MTLCommandBuffer> plainCommand = [q1 commandBuffer];
    require(plain != nil, "plain event creation");
    fill(plainCommand, src, 0x48);
    [plainCommand encodeSignalEvent:plain value:1];
    [plainCommand encodeWaitForEvent:plain value:1];
    copy(plainCommand, src, dst);
    EventCompletion *plainDone = observe(plainCommand);
    [plainCommand commit]; await(plainDone);
    require(pattern(dst, guard, payload, 0x48), "same-CB plain-event output");
    puts("EVENT_EXECUTION_CASE_PASS plain_same_cb");

    id<MTLSharedEvent> ready = [device newSharedEvent], gate = [device newSharedEvent];
    require(ready && gate, "cross-queue events");
    id<MTLCommandBuffer> consumer = [q2 commandBuffer];
    [consumer encodeWaitForEvent:ready value:1]; copy(consumer, src, dst);
    EventCompletion *consumerDone = observe(consumer);
    [consumer commit];
    require(consumer.status >= MTLCommandBufferStatusCommitted &&
            consumer.status < MTLCommandBufferStatusError,
            "commit is visible while the consumer is waiting for its producer");
    id<MTLCommandBuffer> producer = [q1 commandBuffer];
    fill(producer, src, 0xc3);
    [producer encodeSignalEvent:ready value:1];
    [producer encodeWaitForEvent:gate value:1];
    EventCompletion *producerDone = observe(producer);
    [producer commit];
    id<MTLCommandBuffer> later = [q1 commandBuffer]; fill(later, tail, 0x7d);
    EventCompletion *laterDone = observe(later); [later commit];
    await(consumerDone);
    require(pattern(dst, guard, payload, 0xc3), "consumer-first cross-queue output");
    require(!atomic_load(&producerDone->count) && !atomic_load(&laterDone->count),
            "early signal and same-queue head order");
    require(pattern(tail, 0, bytes, 0x6b), "later same-queue work stayed blocked");
    gate.signaledValue = 1;
    await(producerDone); await(laterDone);
    require(pattern(tail, guard, payload, 0x7d), "same-queue tail progresses after CPU wake");
    require(pattern(src, 0, guard, 0xa5) && pattern(src, guard + payload, guard, 0xa5) &&
            pattern(dst, 0, guard, 0x5a) && pattern(dst, guard + payload, guard, 0x5a) &&
            pattern(tail, 0, guard, 0x6b) && pattern(tail, guard + payload, guard, 0x6b), "all buffer guards");
    puts("EVENT_EXECUTION_CASE_PASS consumer_first early_signal queue_head guards");
    surfaceHandshake(device, q1, YES);
    surfaceHandshake(device, q1, NO);
    puts("EVENT_EXECUTION_PASS GPU buffer data and CPU shared-event handshake");
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc != 2 && (argc != 3 || (strcmp(argv[2], "--iosurface-publication") &&
                                        strcmp(argv[2], "--iosurface-queued-publication")))) return 2;
        setvbuf(stdout, NULL, _IONBF, 0);
        id<MTLDevice> device;
        if (!strcmp(argv[1], "--reference")) device = MTLCreateSystemDefaultDevice();
        else {
            setenv("RDNA4M_ALLOW", "1", 1);
            setenv("RADV_DARWIN_MOCK", "0", 1);
            NSError *error = nil;
            require([[NSBundle bundleWithPath:@(argv[1])] loadAndReturnError:&error], "bundle loading");
            device = [[objc_getClass("GarnetDevice") alloc] init];
        }
        require(device != nil, "device creation");
        if (argc == 3 && !strcmp(argv[2], "--iosurface-queued-publication")) {
            queuedSurfacePublication(device);
        } else if (argc == 3) {
            surfacePublication(device, [device newCommandQueue]);
        } else {
            run(device);
            if (strcmp(argv[1], "--reference")) queuedSurfacePublication(device);
        }
        _exit(0);
    }
}
