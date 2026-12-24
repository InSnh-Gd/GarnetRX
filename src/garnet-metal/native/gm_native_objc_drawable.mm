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

- (void)gmPresentAtTime:(CFTimeInterval)time afterDuration:(CFTimeInterval)duration {
    GarnetNativeCommandBuffer *wait = nil;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        std::swap(wait, _renderDone);
    }
    void (^show)(id) = ^(id) {
        [self gmCompletePresentAtTime:time > 0.0 ? time : CACurrentMediaTime() + duration];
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
