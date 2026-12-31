// Live verification for Metal 4 drawable sync, linear IOSurface first-use init, and feedbackQueue.
// Build via: bash src/garnet-metal/tests/run-metal-test.sh --quartz --appkit --iokit --build-only metal4-drawable <out>
// Run:       GARNET_METAL4=1 <out>/test-metal4-drawable [/path/to/GarnetMetal.bundle]
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <Metal/MTL4CommandAllocator.h>
#import <Metal/MTL4CommandBuffer.h>
#import <Metal/MTL4CommandQueue.h>
#import <Metal/MTL4CommitFeedback.h>
#import <Metal/MTL4RenderCommandEncoder.h>
#import <Metal/MTL4RenderPass.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void require(BOOL cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "MTL4_DRAWABLE_FAIL %s\n", msg);
        _exit(1);
    }
}

static const void *const feedback_queue_key = &feedback_queue_key;

static void verify_linear_iosurface_render(id<MTLDevice> device,
                                           id<MTL4CommandQueue> queue,
                                           id<MTL4CommandAllocator> allocator,
                                           id<MTL4CommandBuffer> cb,
                                           void *feedbackTag) API_AVAILABLE(macos(26.0)) {
    const size_t width = 64, height = 64, bpp = 4;
    const size_t bytesPerRow = ((width * bpp) + 255u) & ~255u;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(width),
        (id)kIOSurfaceHeight: @(height),
        (id)kIOSurfaceBytesPerElement: @(bpp),
        (id)kIOSurfaceBytesPerRow: @(bytesPerRow),
        (id)kIOSurfaceAllocSize: @(bytesPerRow * height),
        (id)kIOSurfacePixelFormat: @((uint32_t)0x42475241),
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    require(surface != NULL, "IOSurfaceCreate failed");
    IOSurfaceLock(surface, 0, NULL);
    memset(IOSurfaceGetBaseAddress(surface), 0x11, bytesPerRow * height);
    IOSurfaceUnlock(surface, 0, NULL);

    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:width
                                                                                   height:height
                                                                                mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    require(tex != nil, "newTextureWithDescriptor:iosurface:plane: failed");

    const uint32_t expectedBGRA[2] = {0xff204080u, 0xffc08040u};
    const MTLClearColor colors[2] = {
        MTLClearColorMake(0x20 / 255.0, 0x40 / 255.0, 0x80 / 255.0, 1.0),
        MTLClearColorMake(0xc0 / 255.0, 0x80 / 255.0, 0x40 / 255.0, 1.0),
    };
    for (int frame = 0; frame < 2; ++frame) {
        [allocator reset];
        [cb beginCommandBufferWithAllocator:allocator];
        MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
        pass.colorAttachments[0].texture = tex;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = colors[frame];
        id<MTL4RenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "renderCommandEncoderWithDescriptor: returned nil for IOSurface");
        [enc endEncoding];
        [cb endCommandBuffer];

        MTL4CommitOptions *opts = [MTL4CommitOptions new];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block BOOL onFeedbackQueue = NO;
        __block NSError *feedbackError = nil;
        [opts addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
            onFeedbackQueue = (dispatch_get_specific(feedback_queue_key) == feedbackTag);
            feedbackError = feedback.error;
            dispatch_semaphore_signal(done);
        }];
        id<MTL4CommandBuffer> batch[1] = {cb};
        [queue commit:batch count:1 options:opts];
        require(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
                "IOSurface commit feedback timed out");
        require(feedbackError == nil, "IOSurface commit feedback reported error");
        require(onFeedbackQueue, "feedback handler did not run on descriptor.feedbackQueue");

        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
        const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(surface);
        uint32_t sample = 0;
        memcpy(&sample, base + (height / 2) * bytesPerRow + (width / 2) * bpp, sizeof(sample));
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
        const uint32_t exp = expectedBGRA[frame];
        const int db = abs((int)(sample & 0xffu) - (int)(exp & 0xffu));
        const int dg = abs((int)((sample >> 8) & 0xffu) - (int)((exp >> 8) & 0xffu));
        const int dr = abs((int)((sample >> 16) & 0xffu) - (int)((exp >> 16) & 0xffu));
        const int da = abs((int)((sample >> 24) & 0xffu) - (int)((exp >> 24) & 0xffu));
        require(db <= 2 && dg <= 2 && dr <= 2 && da <= 2, "IOSurface rendered pixel mismatch");
    }
    CFRelease(surface);
}

// WindowServer imports the event of a surface through its port and waits for it on its own queue.
static void verify_event_port(id<MTLDevice> device) {
    id<MTLSharedEvent> event = [device newSharedEvent];
    SEL portSel = sel_registerName("eventPort"), importSel = sel_registerName("newSharedEventWithMachPort:");
    require([event respondsToSelector:portSel], "shared event has no eventPort");
    const mach_port_t port = ((mach_port_t (*)(id, SEL))objc_msgSend)(event, portSel);
    require(port != MACH_PORT_NULL, "eventPort is null");
    typedef id (*Import)(id, SEL, mach_port_t) NS_RETURNS_RETAINED;
    id<MTLSharedEvent> imported = ((Import)objc_msgSend)(device, importSel, port);
    require(imported != nil, "event import through the port failed");
    require([imported respondsToSelector:portSel] &&
            ((mach_port_t (*)(id, SEL))objc_msgSend)(imported, portSel) != MACH_PORT_NULL, "imported event has no port");
    id<MTLCommandQueue> producer = [device newCommandQueue], consumer = [device newCommandQueue];
    for (uint64_t value = 1; value <= 3; ++value) {
        id<MTLCommandBuffer> wait = [consumer commandBuffer];
        [wait encodeWaitForEvent:imported value:value];
        [wait commit];
        usleep(50000);
        require(wait.status != MTLCommandBufferStatusCompleted, "imported event did not hold the queue back");
        id<MTLCommandBuffer> signal = [producer commandBuffer];
        [signal encodeSignalEvent:event value:value];
        [signal commit];
        const CFTimeInterval deadline = CACurrentMediaTime() + 5.0;
        while (wait.status < MTLCommandBufferStatusCompleted && CACurrentMediaTime() < deadline) usleep(500);
        require(wait.status == MTLCommandBufferStatusCompleted, "wait for an imported event did not end");
        require(imported.signaledValue >= value, "imported event value is behind");
    }
}

static void verify_drawable_presentation(id<MTLDevice> device) API_AVAILABLE(macos(26.0)) {
    dispatch_queue_t feedbackQ = dispatch_queue_create("garnet.test.metal4.feedback", DISPATCH_QUEUE_SERIAL);
    void *feedbackTag = (void *)0x4d344651;
    dispatch_queue_set_specific(feedbackQ, feedback_queue_key, feedbackTag, NULL);

    MTL4CommandQueueDescriptor *qDesc = [MTL4CommandQueueDescriptor new];
    qDesc.label = @"metal4-drawable-test";
    qDesc.feedbackQueue = feedbackQ;
    NSError *error = nil;
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueueWithDescriptor:qDesc error:&error];
    // macOS 26 Metal.framework declares feedbackQueue as assign (no retain in setter) yet
    // releases it in MTL4CommandQueueDescriptorInternal::dealloc; clear before qDesc drops.
    qDesc.feedbackQueue = nil;
    require(queue != nil && !error, "newMTL4CommandQueueWithDescriptor:error: failed");

    BOOL nilWaitRejected = NO;
    @try {
        id<MTLDrawable> nilDrawable = nil;
        [queue waitForDrawable:nilDrawable];
    } @catch (NSException *ex) {
        nilWaitRejected = [ex.name isEqualToString:NSInvalidArgumentException];
    }
    require(nilWaitRejected, "waitForDrawable:nil must raise NSInvalidArgumentException");

    BOOL nilSignalRejected = NO;
    @try {
        id<MTLDrawable> nilDrawable = nil;
        [queue signalDrawable:nilDrawable];
    } @catch (NSException *ex) {
        nilSignalRejected = [ex.name isEqualToString:NSInvalidArgumentException];
    }
    require(nilSignalRejected, "signalDrawable:nil must raise NSInvalidArgumentException");

    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandBuffer> cb = [device newCommandBuffer];
    require(allocator && cb, "allocator or command buffer creation failed");

    verify_linear_iosurface_render(device, queue, allocator, cb, feedbackTag);

    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    enum { extent = 128 };
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, extent, extent)
                                                   styleMask:NSWindowStyleMaskTitled
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
    window.releasedWhenClosed = NO;
    window.title = @"Metal 4 Drawable Sync Test";
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    layer.drawableSize = CGSizeMake(extent, extent);
    layer.maximumDrawableCount = 3;
    window.contentView.layer = layer;
    window.contentView.wantsLayer = YES;
    [window center];
    [window makeKeyAndOrderFront:nil];

    if ([layer respondsToSelector:@selector(residencySet)] && layer.residencySet) {
        [queue addResidencySet:layer.residencySet];
    }

    // Signal with no prior pending commit must not deadlock.
    id<CAMetalDrawable> idleDrawable = [layer nextDrawable];
    require(idleDrawable != nil, "initial nextDrawable returned nil");
    [queue signalDrawable:idleDrawable];
    [idleDrawable present];

    // Without a feedbackQueue the handler runs where completions are handled: it must not wait for itself.
    id<MTL4CommandQueue> plainQueue = [device newMTL4CommandQueue];
    id<CAMetalDrawable> handlerDrawable = [layer nextDrawable];
    require(plainQueue != nil && handlerDrawable != nil, "queue or drawable for the handler test missing");
    [allocator reset];
    [cb beginCommandBufferWithAllocator:allocator];
    [cb endCommandBuffer];
    dispatch_semaphore_t handlerDone = dispatch_semaphore_create(0);
    MTL4CommitOptions *handlerOpts = [MTL4CommitOptions new];
    [handlerOpts addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
        (void)feedback;
        [plainQueue signalDrawable:handlerDrawable];
        dispatch_semaphore_signal(handlerDone);
    }];
    id<MTL4CommandBuffer> handlerBatch[1] = {cb};
    [plainQueue commit:handlerBatch count:1 options:handlerOpts];
    require(dispatch_semaphore_wait(handlerDone, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
            "signalDrawable in a feedback handler waits for itself");
    [handlerDrawable present];

    for (int frame = 0; frame < 4; ++frame) {
        @autoreleasepool {
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            require(drawable != nil && drawable.texture != nil, "nextDrawable returned nil");
            require(drawable.texture.device == device, "drawable texture on wrong device");

            [queue waitForDrawable:drawable];
            [allocator reset];
            [cb beginCommandBufferWithAllocator:allocator];
            MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
            pass.colorAttachments[0].texture = drawable.texture;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0.2 * (frame + 1), 0.3, 0.7, 1.0);
            id<MTL4RenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            require(enc != nil, "drawable render encoder failed");
            [enc endEncoding];
            [cb endCommandBuffer];

            MTL4CommitOptions *opts = [MTL4CommitOptions new];
            dispatch_semaphore_t fbDone = dispatch_semaphore_create(0);
            __block BOOL onFeedbackQueue = NO;
            __block NSError *fbErr = nil;
            [opts addFeedbackHandler:^(id<MTL4CommitFeedback> feedback) {
                onFeedbackQueue = (dispatch_get_specific(feedback_queue_key) == feedbackTag);
                fbErr = feedback.error;
                dispatch_semaphore_signal(fbDone);
            }];
            id<MTL4CommandBuffer> batch[1] = {cb};
            [queue commit:batch count:1 options:opts];
            [queue signalDrawable:drawable];
            [drawable present];

            require(dispatch_semaphore_wait(fbDone, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
                    "drawable commit feedback timed out");
            require(fbErr == nil, "drawable commit feedback reported error");
            require(onFeedbackQueue, "drawable feedback did not run on descriptor.feedbackQueue");
        }
    }
    [window orderOut:nil];
}

int main(int argc, const char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        if (argc > 2) {
            fputs("Usage: test-metal4-drawable [/path/to/GarnetMetal.bundle]\n", stderr);
            return 2;
        }
        if (@available(macOS 26.0, *)) {
            setenv("GARNET_METAL4", "1", 1);
            id<MTLDevice> device = nil;
            if (argc == 2) {
                setenv("RDNA4M_ALLOW", "1", 1);
                NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
                NSError *err = nil;
                require([bundle loadAndReturnError:&err], "failed to load GarnetMetal.bundle");
                device = [[[bundle classNamed:@"GarnetDevice"] alloc] init];
            } else {
                device = MTLCreateSystemDefaultDevice();
            }
            require(device != nil, "MTLDevice unavailable");
            require([device supportsFamily:MTLGPUFamilyMetal4], "MTLGPUFamilyMetal4 required");
            verify_event_port(device);
            puts("SHARED_EVENT_PORT_PASS");
            if (getenv("EVENT_PORT_ONLY")) return 0;
            verify_drawable_presentation(device);
            puts("MTL4_DRAWABLE_PASS");
            return 0;
        }
        fputs("MTL4_DRAWABLE_SKIP requires macOS 26\n", stderr);
        return 2;
    }
}
