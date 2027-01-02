/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_drawable.mm - Pure-native Objective-C++ GarnetNativeDrawable
 * backed by IOSurface + GarnetNativeTexture (gm_native_iosurface / surface).
 */
#import "gm_native_objc_drawable.h"
#import "gm_native_objc_objects.h"

#include <mutex>
#include <vector>

@implementation GarnetNativeDrawable {
    std::mutex _mutex;
    std::vector<void (^)(id)> _presentedHandlers;
    BOOL _presented;
    CFTimeInterval _presentedTime;
    GarnetNativeCommandBuffer *_renderDone;
}

- (nullable instancetype)initWithTexture:(GarnetNativeTexture *)texture
                                   layer:(nullable id)layer
                              drawableID:(NSUInteger)drawableID {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!texture) {
        return nil;
    }
    _texture = texture;
    _layer = layer;
    _drawableID = drawableID;
    _presented = NO;
    _presentedTime = 0.0;
    return self;
}

- (BOOL)isPresented {
    std::lock_guard<std::mutex> lock(_mutex);
    return _presented;
}

- (CFTimeInterval)presentedTime {
    std::lock_guard<std::mutex> lock(_mutex);
    return _presentedTime;
}

- (void)gmPresentAfter:(GarnetNativeCommandBuffer *)commandBuffer {
    std::lock_guard<std::mutex> lock(_mutex);
    _renderDone = commandBuffer;
}

static dispatch_queue_t gm_drawable_present_queue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = dispatch_queue_create("garnet.native.drawable.present", DISPATCH_QUEUE_SERIAL);
    });
    return q;
}

- (void)gmPresentAtTime:(CFTimeInterval)time afterDuration:(CFTimeInterval)duration {
    GarnetNativeCommandBuffer *wait = nil;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        std::swap(wait, _renderDone);
    }
    void (^show)(id) = ^(id) {
        double targetSec = 0.0;
        const int64_t delayNs = gm::native::compute_drawable_present_delay_ns(
            CACurrentMediaTime(), time, duration, targetSec);
        if (delayNs > 0) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delayNs),
                           gm_drawable_present_queue(), ^{
                [self gmCompletePresentAtTime:targetSec];
            });
        } else {
            [self gmCompletePresentAtTime:targetSec];
        }
    };
    if (wait) [wait addCompletedHandler:show];
    else show(nil);
}

- (void)present { [self gmPresentAtTime:0.0 afterDuration:0.0]; }
- (void)presentAtTime:(CFTimeInterval)presentationTime { [self gmPresentAtTime:presentationTime afterDuration:0.0]; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)duration { [self gmPresentAtTime:0.0 afterDuration:duration]; }

- (void)addPresentedHandler:(void (^)(id drawable))block {
    if (!block) {
        return;
    }
    void (^copyBlock)(id) = [block copy];
    bool alreadyPresented = false;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_presented) {
            alreadyPresented = true;
        } else {
            _presentedHandlers.push_back(copyBlock);
        }
    }
    if (alreadyPresented) {
        copyBlock(self);
    }
}

- (void)gmCompletePresentAtTime:(CFTimeInterval)presentationTime {
    const auto syncMode = gm::native::resolve_drawable_present_sync_mode(
        [_texture gmHasIoSurface] != NO,
        [_texture gmIsIoAccelVram] != NO,
        [_texture gmIsIoSurfaceHostImport] != NO);
    if (syncMode == gm::native::DrawablePresentSyncMode::IoAccelVramPublishOnly) {
        [_texture gmPublishIoAccelWriteWithError:nil];
    } else if (syncMode == gm::native::DrawablePresentSyncMode::LinearMirrorCopy &&
               [_texture gmHasIoSurface]) {
        [_texture gmSyncToIoSurfaceWithError:nil];
    }

    id layerObj = self.layer;
    IOSurfaceRef surf = [_texture iosurface];
    if (layerObj && surf && [layerObj isKindOfClass:[CALayer class]]) {
        CALayer *caLayer = static_cast<CALayer *>(layerObj);
        id retainedSurf = (__bridge id)surf;
        if ([NSThread isMainThread]) {
            caLayer.contents = retainedSurf;
        } else {
            dispatch_async(dispatch_get_main_queue(), ^{
                caLayer.contents = retainedSurf;
            });
        }
    }

    std::vector<void (^)(id)> handlers;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_presented) {
            return;
        }
        _presented = YES;
        _presentedTime = presentationTime;
        handlers.swap(_presentedHandlers);
    }

    for (auto &fn : handlers) {
        if (fn) {
            fn(self);
        }
    }
}

@end
