/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_drawable.h - Hidden-visibility Objective-C++ CAMetalDrawable
 * wrapper over IOSurface-backed GarnetNativeTexture and gm_native_iosurface.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_DRAWABLE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_DRAWABLE_H

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include "gm_native_objc_texture.h"

#include <cstdint>

NS_ASSUME_NONNULL_BEGIN

__attribute__((visibility("hidden")))
@interface GarnetNativeDrawable : NSObject

@property (nonatomic, readonly) GarnetNativeTexture *texture;
@property (nonatomic, readonly, nullable, weak) id layer;
@property (nonatomic, readonly) NSUInteger drawableID;
@property (nonatomic, readonly) CFTimeInterval presentedTime;
@property (nonatomic, readonly, getter=isPresented) BOOL presented;

- (nullable instancetype)initWithTexture:(GarnetNativeTexture *)texture
                                   layer:(nullable id)layer
                              drawableID:(NSUInteger)drawableID;

- (void)present;
/* Presenting then waits, without blocking the caller, until `commandBuffer` has finished. */
- (void)gmPresentAfter:(GarnetNativeCommandBuffer *)commandBuffer;
- (void)presentAtTime:(CFTimeInterval)presentationTime;
- (void)presentAfterMinimumDuration:(CFTimeInterval)duration;
- (void)addPresentedHandler:(void (^)(id drawable))block;

/* Internal present execution invoked by command buffer completion. */
- (void)gmCompletePresentAtTime:(CFTimeInterval)presentationTime;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_DRAWABLE_H */
