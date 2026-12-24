/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_tile.h - Hidden-visibility Objective-C++ Metal Tile Shader and
 * Imageblock pipeline & encoder state (gated by GARNET_NATIVE_TILE=1;
 * WindowServer always disabled).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TILE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TILE_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_objc_objects.h"
#include "gm_native_tile.h"

#include <memory>

NS_ASSUME_NONNULL_BEGIN

namespace gm::native::mtl {
/* The kernel a tile pipeline is built from. */
MTLComputePipelineDescriptor *tile_kernel_descriptor(MTLTileRenderPipelineDescriptor *descriptor);
}

__attribute__((visibility("hidden")))
@interface GarnetNativeTileRenderPipelineState : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy, nullable) NSString *label;
@property (nonatomic, readonly) NSUInteger maxTotalThreadsPerThreadgroup;
@property (nonatomic, readonly) NSUInteger threadExecutionWidth;
@property (nonatomic, readonly) NSUInteger imageblockMemoryLength;
@property (nonatomic, readonly) BOOL threadgroupSizeMatchesTileSize;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                              options:(MTLPipelineOption)options
                                error:(NSError * _Nullable * _Nullable)error;

- (const gm::native::TileImageblockLayout &)gmImageblockLayout;
- (GarnetNativeComputePipelineState *)gmComputePipeline;
- (uint32_t)gmSampleCount;
- (BOOL)gmWriteInlineSamplers:(void *)table
                         core:(gm::native::mtl::GarnetDeviceCore &)core
                        error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmBuildTilePlanForLayout:(const gm::native::TileImageblockLayout &)layout
                         threads:(MTLSize)threads
                         outPlan:(gm::native::TilePipelinePlan &)outPlan
                           error:(NSError * _Nullable * _Nullable)error;

@end

@class GarnetNativeRenderCommandEncoder;

__attribute__((visibility("hidden")))
@interface GarnetNativeTileEncoderState : NSObject

- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device;

- (void)setTilePipelineState:(nullable GarnetNativeTileRenderPipelineState *)pipelineState;
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height;
- (NSUInteger)tileWidth;
- (NSUInteger)tileHeight;
- (void)setTileBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setTileTexture:(nullable id)texture atIndex:(NSUInteger)index;
- (void)setTileSamplerState:(nullable id)sampler atIndex:(NSUInteger)index;
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
/* A function table or acceleration structure, which the shader sees as an address in a buffer slot. */
- (void)setTileTable:(nullable id)table ofClass:(Class)cls atIndex:(NSUInteger)index;
- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile;
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile
                       encoder:(nullable GarnetNativeRenderCommandEncoder *)encoder;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TILE_H */
