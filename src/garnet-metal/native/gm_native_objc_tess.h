/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_tess.h - Hidden-visibility Objective-C++ Tessellation
 * descriptor validation and GarnetNativeRenderCommandEncoder category
 * (default-OFF via GARNET_NATIVE_TESS=1; WindowServer always disabled).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TESS_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TESS_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#import "gm_native_objc_render.h"

NS_ASSUME_NONNULL_BEGIN

namespace gm::native::mtl {

/* Returns YES when descriptor tessellation fields are valid (and enabled if active). */
BOOL validate_tess_render_descriptor(MTLRenderPipelineDescriptor *rpd,
                                     bool isWindowServer,
                                     NSError * _Nullable * _Nullable error);

} // namespace gm::native::mtl

@interface GarnetNativeRenderCommandEncoder (Tessellation)

- (void)setTessellationFactorBuffer:(nullable id)buffer
                             offset:(NSUInteger)offset
                     instanceStride:(NSUInteger)instanceStride;
- (void)setTessellationFactorScale:(float)scale;
- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints
         patchStart:(NSUInteger)patchStart
         patchCount:(NSUInteger)patchCount
   patchIndexBuffer:(nullable id)patchIndexBuffer
patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
      instanceCount:(NSUInteger)instanceCount
       baseInstance:(NSUInteger)baseInstance;
- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints
                patchStart:(NSUInteger)patchStart
                patchCount:(NSUInteger)patchCount
          patchIndexBuffer:(nullable id)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id)controlPointIndexBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
             instanceCount:(NSUInteger)instanceCount
              baseInstance:(NSUInteger)baseInstance;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TESS_H */
