// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

@interface NSObject (NativeDepthDevice)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

static BOOL run(id<MTLDevice> device, MTLPixelFormat format, BOOL invalid) {
    const NSUInteger w = 37, h = 19, pitch = 256, start = 256, bytes = pitch * (h + 2);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                               width:w height:h mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> a = [device newTextureWithDescriptor:td];
    id<MTLTexture> b = [device newTextureWithDescriptor:td];
    id<MTLBuffer> input = [device newBufferWithLength:bytes options:0];
    id<MTLBuffer> output = [device newBufferWithLength:bytes options:0];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLBlitCommandEncoder> enc = [cmd blitCommandEncoder];
    if (!a || !b || !input.contents || !output.contents || !enc) {
        NSLog(@"missing depth resources %@ %@", a, b);
        return NO;
    }
    uint8_t *src = input.contents, *dst = output.contents;
    uint8_t expected[256 * 21];
    memset(expected, 0xa5, bytes);
    memset(dst, 0xa5, bytes);
    memset(src, 0, bytes);
    NSUInteger step = format == MTLPixelFormatDepth16Unorm ? 2 : 4;
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            uint8_t *p = src + start + y * pitch + x * step;
            if (step == 2) *(uint16_t *)p = (uint16_t)((x + y * w) * 317);
            else *(float *)p = (x + y * w) / 1024.0f;
        }
        memcpy(expected + start + y * pitch, src + start + y * pitch, w * step);
    }
    MTLSize all = MTLSizeMake(w, h, 1);
    for (id<MTLTexture> tex in @[a, b])
        [enc copyFromBuffer:input sourceOffset:start sourceBytesPerRow:pitch sourceBytesPerImage:pitch * h
                 sourceSize:all toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
    [enc copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(3,2,0)
               sourceSize:MTLSizeMake(17,9,1) toTexture:b destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(invalid ? w - 16 : 11,6,0)];
    for (unsigned y = 0; y < 9; ++y)
        memcpy(expected + start + (6+y)*pitch + 11*step, src + start + (2+y)*pitch + 3*step, 17*step);
    // A nonzero upload origin must not change any pixel outside the scissor.
    [enc copyFromBuffer:input sourceOffset:start + 4*pitch sourceBytesPerRow:pitch sourceBytesPerImage:3*pitch
             sourceSize:MTLSizeMake(7,3,1) toTexture:b destinationSlice:0 destinationLevel:0
      destinationOrigin:MTLOriginMake(5,1,0)];
    for (unsigned y = 0; y < 3; ++y)
        memcpy(expected + start + (1+y)*pitch + 5*step, src + start + (4+y)*pitch, 7*step);

    [enc copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
               sourceSize:all toBuffer:output destinationOffset:start destinationBytesPerRow:pitch
        destinationBytesPerImage:pitch*h];
    // Reuse the last guard row for a separate single-row read at a nonzero origin.
    [enc copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(12,7,0)
               sourceSize:MTLSizeMake(9,1,1) toBuffer:output destinationOffset:start + h*pitch
        destinationBytesPerRow:pitch destinationBytesPerImage:pitch];
    memcpy(expected + start + h*pitch, expected + start + 7*pitch + 12*step, 9*step);
    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    if (invalid) return cmd.status == MTLCommandBufferStatusError && cmd.error != nil;
    if (cmd.status != MTLCommandBufferStatusCompleted) {
        NSLog(@"depth %lu failed %@", (unsigned long)format, cmd.error);
        return NO;
    }
    for (NSUInteger i = 0; i < bytes; ++i) {
        if (expected[i] != dst[i]) {
            NSLog(@"depth %lu byte %lu expected %02x got %02x", (unsigned long)format,
                  (unsigned long)i, expected[i], dst[i]);
            return NO;
        }
    }
    return YES;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2 || ![[NSBundle bundleWithPath:@(argv[1])] load]) return 2;
        NSError *error = nil;
        id<MTLDevice> device = [NSClassFromString(@"GarnetDevice") createDefaultDeviceWithError:&error];
        if (!device) { NSLog(@"%@", error); return 1; }
        BOOL ok = YES;
        for (NSNumber *fmt in @[@(MTLPixelFormatDepth16Unorm), @(MTLPixelFormatDepth32Float)]) {
            BOOL pass = run(device, fmt.unsignedIntegerValue, NO) && run(device, fmt.unsignedIntegerValue, YES);
            printf("depth %lu %s\n", fmt.unsignedLongValue, pass ? "PASS" : "FAIL");
            ok &= pass;
        }
        return ok ? 0 : 1;
    }
}
