// SPDX-License-Identifier: MIT
// Shared events and textures reached through the handles another process would receive.
#import "gm_live_fixture.h"

#define REQUIRE(x, ...) do { if (!(x)) { fprintf(stderr, "SHARED_OBJECTS_FAIL " __VA_ARGS__); fputc('\n', stderr); return 1; } } while (0)

static BOOL reached(id<MTLSharedEvent> event, uint64_t value) {
    for (int i = 0; i < 200 && event.signaledValue < value; ++i) usleep(10000);
    return event.signaledValue >= value;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = gm_live_device();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        REQUIRE(device && queue, "device");

        /* With the bundle already loaded, Metal instantiates this class for the accelerator. */
        BOOL enumerated = NO;
        for (id<MTLDevice> other in MTLCopyAllDevices())
            enumerated |= [other class] == [device class] && other.registryID == device.registryID;
        REQUIRE(enumerated, "Metal does not enumerate the driver's device class");

        id<MTLSharedEvent> event = [device newSharedEvent];
        event.signaledValue = 3;
        MTLSharedEventHandle *handle = [event newSharedEventHandle];
        id<MTLSharedEvent> peer = handle ? [device newSharedEventWithHandle:handle] : nil;
        REQUIRE(peer && peer != event && peer.signaledValue == 3, "event handle import value=%llu", peer.signaledValue);
        __block uint64_t notified = 0;
        MTLSharedEventListener *listener = [MTLSharedEventListener new];
        [peer notifyListener:listener atValue:5 block:^(id<MTLSharedEvent> e, uint64_t value) { (void)e; notified = value; }];
        id<MTLCommandBuffer> signal = [queue commandBuffer];
        [signal encodeSignalEvent:event value:5];
        [signal commit];
        REQUIRE(reached(peer, 5), "GPU signal did not reach the imported event");
        for (int i = 0; i < 200 && !notified; ++i) usleep(10000);
        REQUIRE(notified >= 5, "imported event listener was not called");

        id<MTLBuffer> buffer = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        memset(buffer.contents, 0, 4096);
        id<MTLCommandBuffer> waiting = [queue commandBuffer];
        [waiting encodeWaitForEvent:event value:9];
        id<MTLBlitCommandEncoder> blit = [waiting blitCommandEncoder];
        [blit fillBuffer:buffer range:NSMakeRange(0, 4096) value:0x5a];
        [blit endEncoding];
        [waiting commit];
        usleep(100000);
        REQUIRE(((uint8_t *)buffer.contents)[0] == 0, "work ran before the peer signalled");
        peer.signaledValue = 9;
        [waiting waitUntilCompleted];
        REQUIRE(!waiting.error && ((uint8_t *)buffer.contents)[4095] == 0x5a, "peer signal did not release the GPU wait");

        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:200 height:50 mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> texture = [device newSharedTextureWithDescriptor:desc];
        REQUIRE(texture && texture.shareable, "shared texture creation");
        id<MTLTexture> other = [device newSharedTextureWithHandle:[texture newSharedTextureHandle]];
        REQUIRE(other && other.width == 200 && other.height == 50 && other.pixelFormat == MTLPixelFormatBGRA8Unorm,
                "shared texture import");
        id<MTLCommandBuffer> draw = [queue commandBuffer];
        [[draw renderCommandEncoderWithDescriptor:gm_live_color_pass(texture, MTLClearColorMake(1, 0.4, 0.2, 1), nil)] endEncoding];
        [draw commit];
        [draw waitUntilCompleted];
        id<MTLBuffer> pixels = [device newBufferWithLength:1024 * 50 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> read = [queue commandBuffer];
        gm_live_encode_readback(read, other, 0, 200, 50, pixels, 1024);
        [read commit];
        [read waitUntilCompleted];
        const uint8_t *last = (const uint8_t *)pixels.contents + 1024 * 49 + 199 * 4;
        REQUIRE(last[0] == 51 && last[1] == 102 && last[2] == 255 && last[3] == 255, "importer read %u,%u,%u,%u",
                last[0], last[1], last[2], last[3]);
        puts("SHARED_OBJECTS_PASS event=signal,listener,wait texture=render,read");
    }
    return 0;
}
