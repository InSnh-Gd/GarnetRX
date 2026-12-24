/*
 * gm_live_fixture.h - Shared helper for live macOS Metal test fixtures.
 */
#ifndef GM_LIVE_FIXTURE_H
#define GM_LIVE_FIXTURE_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <string.h>

static inline id<MTLDevice> gm_live_device(void) {
    /* Test the bundle that was built, not the installed one. */
    const char *path = getenv("GARNET_TEST_BUNDLE");
    if (path) {
        NSBundle *bundle = [NSBundle bundleWithPath:@(path)];
        id<MTLDevice> device = [bundle load] ? [[bundle classNamed:@"GarnetDevice"] new] : nil;
        if (!device) fprintf(stderr, "FAIL cannot open the device of %s\n", path);
        return device;
    }
    NSArray<id<MTLDevice>> *list = MTLCopyAllDevices();
    for (id<MTLDevice> cand in list) {
        NSString *nm = cand.name;
        if ([nm containsString:@"Garnet"] || [nm containsString:@"Radeon"]) return cand;
    }
    return MTLCreateSystemDefaultDevice();
}

static inline id<MTLTexture> gm_live_rt2d(id<MTLDevice> dev, MTLPixelFormat fmt,
                                          NSUInteger width, NSUInteger height, NSUInteger samples) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor new];
    desc.pixelFormat = fmt;
    desc.width = width;
    desc.height = height;
    desc.mipmapLevelCount = 1;
    desc.sampleCount = samples;
    desc.textureType = (samples > 1) ? MTLTextureType2DMultisample : MTLTextureType2D;
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | (samples == 1 ? MTLTextureUsageShaderRead : 0);
    return [dev newTextureWithDescriptor:desc];
}

static inline MTLRenderPassDescriptor *gm_live_color_pass(id<MTLTexture> target,
                                                          MTLClearColor clearVal,
                                                          id<MTLTexture> resolveTarget) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
    MTLRenderPassColorAttachmentDescriptor *att0 = pass.colorAttachments[0];
    att0.texture = target;
    att0.clearColor = clearVal;
    att0.loadAction = MTLLoadActionClear;
    if (resolveTarget) {
        att0.resolveTexture = resolveTarget;
        att0.storeAction = MTLStoreActionMultisampleResolve;
    } else {
        att0.storeAction = MTLStoreActionStore;
    }
    return pass;
}

static inline void gm_live_encode_readback(id<MTLCommandBuffer> cb, id<MTLTexture> srcTex,
                                           NSUInteger slice, NSUInteger w, NSUInteger h,
                                           id<MTLBuffer> dstBuf, NSUInteger rowPitch) {
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    MTLOrigin zero = { 0, 0, 0 };
    MTLSize extent = { w, h, 1 };
    [blit copyFromTexture:srcTex
              sourceSlice:slice
              sourceLevel:0
             sourceOrigin:zero
               sourceSize:extent
                 toBuffer:dstBuf
        destinationOffset:0
   destinationBytesPerRow:rowPitch
 destinationBytesPerImage:rowPitch * h];
    [blit endEncoding];
}

#endif /* GM_LIVE_FIXTURE_H */
