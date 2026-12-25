/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render.h - Hidden-visibility Objective-C++
 * MTLRenderPipelineState and MTLRenderCommandEncoder backed by
 * NativeMetal-AMD (AIR -> NIR -> ACO GFX12) and NativeGfxRunner direct PM4.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_gfx_runner.h"
#include "gm_native_mtl_gfx_state.h"
#include "gm_native_objc_objects.h"
#include "gm_native_objc_texture.h"

#include <cstdint>
#include <memory>

NS_ASSUME_NONNULL_BEGIN

@class GarnetNativeRenderPipelineState;
@class GarnetNativeRenderCommandEncoder;
@class GarnetNativeTileRenderPipelineState;

namespace gm::native {
struct TilePipelinePlan;
struct TileDispatchRequest;
}

namespace gm::native::ba {
struct ArchiveRenderPayload;
}

__attribute__((visibility("hidden")))
@interface GarnetNativeRenderPipelineState : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy, nullable) NSString *label;
@property (nonatomic, readonly) NSUInteger maxTotalThreadsPerThreadgroup;
@property (nonatomic, readonly) NSUInteger threadExecutionWidth;
@property (nonatomic, readonly) BOOL supportIndirectCommandBuffers;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error;
- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                    outArchivePayload:(gm::native::ba::ArchiveRenderPayload * _Nullable)outPayload
                                error:(NSError * _Nullable * _Nullable)error;
- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                       archivePayload:(const gm::native::ba::ArchiveRenderPayload &)payload
                                error:(NSError * _Nullable * _Nullable)error;

- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore;
- (const gm_native_gfx_pipeline_state_t &)gmGfxPipelineState;
/* A logic operation (0 = none, else 1 + its number), samples nothing may cover, and the depth write switch. */
- (void)gmSetRasterOp:(uint8_t)op samplesOff:(uint32_t)samplesOff depthStencilWrites:(BOOL)writes;
- (const gm_native_gfx_pso_pm4_chunk_t &)gmBakedPipelinePm4;
- (const gm_native_gfx_blend_state_t &)gmBlendForAttachment:(NSUInteger)index;
- (BOOL)gmHasFragmentStage;
- (BOOL)gmVsUsesStageTable;
- (BOOL)gmFsUsesStageTable;
- (uint8_t)gmVsInlineCount;
- (uint8_t)gmVsInlineSlot:(uint8_t)i;
- (uint8_t)gmFsInlineCount;
- (uint8_t)gmFsInlineSlot:(uint8_t)i;
- (uint32_t)gmVsNumVgprs;
- (uint32_t)gmFsNumVgprs;
- (uint32_t)gmVsLdsBytes;
- (uint32_t)gmMaxScratchBytesPerWave;
- (uint32_t)gmSampleCount;
- (uint32_t)gmMaxVertexAmplificationCount;
- (BOOL)gmAlphaToCoverage;
- (BOOL)gmAlphaToOne;
- (BOOL)gmRasterizationEnabled;
- (BOOL)gmFsUsesDiscard;
- (BOOL)gmFsWritesDepth;
- (nullable id)functionHandleWithFunction:(id)function stage:(MTLRenderStages)stage;
- (nullable id)functionHandleWithName:(NSString *)name stage:(MTLRenderStages)stage;
- (nullable id)newVisibleFunctionTableWithDescriptor:(id)descriptor stage:(MTLRenderStages)stage;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeRenderCommandEncoder : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                                        device:(GarnetDevice *)device
                                    descriptor:(id)descriptor
                                         error:(NSError * _Nullable * _Nullable)error;

- (void)setRenderPipelineState:(id)pipelineState;
- (void)setViewport:(MTLViewport)viewport;
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count;
- (void)setScissorRect:(MTLScissorRect)rect;
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count;
- (void)setCullMode:(MTLCullMode)cullMode;
- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding;
- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode;
- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode;
- (void)setDepthStencilState:(nullable id)depthStencilState;
- (void)setStencilReferenceValue:(uint32_t)referenceValue;
- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue
                   backReferenceValue:(uint32_t)backReferenceValue;
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha;

- (void)setVertexBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setVertexTexture:(nullable id)texture atIndex:(NSUInteger)index;
- (void)setVertexSamplerState:(nullable id)sampler atIndex:(NSUInteger)index;
- (void)setVertexVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex;
- (void)setVertexVisibleFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)tables
                       withBufferRange:(NSRange)range;
- (void)setVertexIntersectionFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex;
- (void)setVertexIntersectionFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)tables
                            withBufferRange:(NSRange)range;
- (void)setVertexAccelerationStructure:(nullable id)accelerationStructure
                         atBufferIndex:(NSUInteger)bufferIndex;

- (void)setFragmentBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setFragmentTexture:(nullable id)texture atIndex:(NSUInteger)index;
- (void)setFragmentSamplerState:(nullable id)sampler atIndex:(NSUInteger)index;
- (void)setFragmentVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex;
- (void)setFragmentVisibleFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)tables
                         withBufferRange:(NSRange)range;
- (void)setFragmentIntersectionFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex;
- (void)setFragmentIntersectionFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)tables
                              withBufferRange:(NSRange)range;
- (void)setFragmentAccelerationStructure:(nullable id)accelerationStructure
                           atBufferIndex:(NSUInteger)bufferIndex;
- (void)useResource:(nullable id)resource usage:(MTLResourceUsage)usage;
- (void)useResources:(const id _Nullable __unsafe_unretained * _Nullable)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage;

- (void)setVertexAmplificationCount:(NSUInteger)count
                       viewMappings:(const MTLVertexAmplificationViewMapping * _Nullable)viewMappings;

- (void)setMeshBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setMeshBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setMeshBuffers:(const id _Nullable __unsafe_unretained * _Nullable)buffers
               offsets:(const NSUInteger * _Nullable)offsets
             withRange:(NSRange)range;
- (void)setMeshBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setMeshTexture:(nullable id)texture atIndex:(NSUInteger)index;
- (void)setMeshTextures:(const id _Nullable __unsafe_unretained * _Nullable)textures
              withRange:(NSRange)range;
- (void)setMeshSamplerState:(nullable id)sampler atIndex:(NSUInteger)index;
- (void)setMeshSamplerStates:(const id _Nullable __unsafe_unretained * _Nullable)samplers
                   withRange:(NSRange)range;
- (void)setMeshVisibleFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex;
- (void)setMeshIntersectionFunctionTable:(nullable id)table atBufferIndex:(NSUInteger)bufferIndex;
- (void)setMeshAccelerationStructure:(nullable id)as atBufferIndex:(NSUInteger)bufferIndex;
- (void)drawMeshThreadgroups:(MTLSize)threadgroupsPerGrid
 threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
   threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup;
- (void)drawMeshThreadgroupsWithIndirectBuffer:(id)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                   threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
                     threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup;

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount;
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount;
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance;

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance;

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
        indirectBuffer:(id)indirectBuffer
  indirectBufferOffset:(NSUInteger)indirectBufferOffset;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
               indirectBuffer:(id)indirectBuffer
         indirectBufferOffset:(NSUInteger)indirectBufferOffset;

- (void)sampleCountersInBuffer:(id)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier;
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset;

- (void)updateFence:(id)fence afterStages:(MTLRenderStages)stages;
- (void)waitForFence:(id)fence beforeStages:(MTLRenderStages)stages;
- (void)endEncoding;
- (GarnetNativeCommandBuffer *)gmCommandBuffer;
- (BOOL)gmIsEnded;
- (nullable GarnetNativeRenderPipelineState *)gmActiveRenderPipeline;
- (void)gmRecordTessDraw:(const gm::native::NativeGfxDrawCall &)call
         retainedBuffers:(NSArray<GarnetNativeBuffer *> *)retainedBuffers;
- (void)gmRecordTileDispatch:(const gm::native::TilePipelinePlan &)plan
                         req:(const gm::native::TileDispatchRequest &)req
                      bufVAs:(const uint64_t *)bufVAs
                     bufLens:(const uint32_t *)bufLens
             retainedBuffers:(NSArray<GarnetNativeBuffer *> *)retainedBuffers
                    textures:(const std::vector<std::pair<uint32_t, GarnetNativeTexture *>> &)textures
                    samplers:(const std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> &)samplers
            retainedPipeline:(GarnetNativeTileRenderPipelineState *)retainedPipeline;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RENDER_H */
