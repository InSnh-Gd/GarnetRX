// SPDX-License-Identifier: MIT
#pragma once

#import "gm_native_objc_heap.h"

__attribute__((visibility("hidden")))
@interface GarnetNativeSparseTexture : NSObject
@property(nonatomic, readonly) GarnetNativeSparseHeap *heap;
@property(nonatomic, readonly) GarnetDevice *device;
@property(nonatomic, readonly) MTLTextureUsage usage;
@property(nonatomic, readonly) GarnetNativeSparseTexture *parentTexture;
@property(nonatomic, readonly) MTLPixelFormat pixelFormat;
@property(nonatomic, readonly) MTLTextureType textureType;
@property(nonatomic, readonly) NSUInteger mipmapLevelCount;
@property(nonatomic, readonly) NSUInteger width;
@property(nonatomic, readonly) NSUInteger height;
@property(nonatomic, copy) NSString *label;
- (BOOL)gmBuildSqImgRsrc:(uint32_t *)words error:(NSError **)error;
@end

namespace gm::native::mtl {
NativeSubmitResult submit_sparse_images(const std::vector<GarnetNativeSparseTexture *> &textures,
                                        const std::function<NativeSubmitResult()> &submit, uint64_t &ticket);
}
