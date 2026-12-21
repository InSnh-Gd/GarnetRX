/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_heap.h - Hidden-visibility Objective-C++ MTLHeap backed by a
 * real VRAM/GTT NativeBuffer and gm::native::mtl::MtlHeapAllocator.
 *
 * Child GarnetNativeBuffer / GarnetNativeTexture objects hold a strong ref to
 * their parent GarnetNativeHeap and return their sub-allocation handle on
 * dealloc without freeing the heap backing BO early.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_HEAP_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_HEAP_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_mtl_heap_sync_state.h"
#include "gm_native_objc_objects.h"
#include "gm_native_sparse_prt.h"

#include <cstdint>
#include <memory>

NS_ASSUME_NONNULL_BEGIN

MTLSize gm_sparse_tile_size(MTLTextureType textureType, MTLPixelFormat pixelFormat,
                            NSUInteger sampleCount, NSInteger sparsePageSize);

__attribute__((visibility("hidden")))
@interface GarnetNativeHeap : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;
@property (nonatomic, readonly) MTLStorageMode storageMode;
@property (nonatomic, readonly) MTLCPUCacheMode cpuCacheMode;
@property (nonatomic, readonly) MTLHazardTrackingMode hazardTrackingMode;
@property (nonatomic, readonly) MTLResourceOptions resourceOptions;
@property (nonatomic, readonly) MTLHeapType type;
@property (nonatomic, readonly) NSUInteger size;
@property (nonatomic, readonly) NSUInteger usedSize;
@property (nonatomic, readonly) NSUInteger currentAllocatedSize;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error;

- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment;
- (void)makeAliasable;
- (BOOL)isAliasable;

- (nullable id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (nullable id)newBufferWithLength:(NSUInteger)length
                           options:(MTLResourceOptions)options
                            offset:(NSUInteger)offset;

- (nullable id)newTextureWithDescriptor:(id)descriptor;
- (nullable id)newTextureWithDescriptor:(id)descriptor offset:(NSUInteger)offset;

- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount;
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount
                          sparsePageSize:(NSInteger)sparsePageSize;

/* Internal sparse PRT layout & atomic batch-plan hooks (hidden). */
- (NSUInteger)gmSparsePageSizeBytes;
- (nullable id)gmNewSparseTextureWithDescriptor:(id)descriptor
                                          error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmUpdateSparseTextureMappings:(gm::native::NativeSparsePageTableManager &)pageTable
                             requests:(const gm::native::SparseTileUpdateRequest *)requests
                                count:(size_t)count
                              outPlan:(nullable gm::native::SparseBatchPlanResult *)outPlan
                                error:(NSError * _Nullable * _Nullable)error;

/* Internal child lifecycle hooks (hidden). */
- (void)gmReleaseAllocHandle:(uint64_t)handle;
- (void)gmMarkAllocAliasable:(uint64_t)handle;
- (void)gmTrackChild:(id)child;
- (NSArray *)gmLiveChildren;
- (const gm::native::NativeBuffer &)gmBackingBO;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeSparseHeap : GarnetNativeHeap
@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_HEAP_H */
