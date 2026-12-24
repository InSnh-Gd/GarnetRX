/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_mesh.h - Hidden-visibility Objective-C++
 * mesh-only MTLRenderPipelineState (single GFX ring, no object/ACE stage)
 * backed by NativeMetal-AMD (AIR -> NIR -> ACO GFX12) and NativeGfxRunner.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_MESH_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_MESH_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_cache.h"
#include "gm_native_gfx_runner.h"
#include "gm_native_mesh_gang_pure.h"
#include "gm_native_mesh_stage_a_pure.h"
#include "gm_native_mesh_tess.h"
#include "gm_native_mtl_gfx_state.h"
#include "gm_native_objc_objects.h"

#include <cstdint>
#include <memory>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

namespace gm::native::mtl {
/* What a pipeline build exchanges with binary archives. The key and payload come out. */
struct MeshArchiveRequest {
    bool failOnMiss = false; /* MTLPipelineOptionFailOnBinaryArchiveMiss */
    bool capture = false;    /* The caller is adding the pipeline to an archive. */
    gm::native::Sha256Digest key{};
    std::vector<uint8_t> payload;
};
} // namespace gm::native::mtl

__attribute__((visibility("hidden")))
@interface GarnetNativeMeshRenderPipelineState : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy, nullable) NSString *label;
@property (nonatomic, readonly) NSUInteger maxTotalThreadsPerMeshThreadgroup;
@property (nonatomic, readonly) NSUInteger meshThreadExecutionWidth;
@property (nonatomic, readonly) NSUInteger maxTotalThreadsPerObjectThreadgroup;
@property (nonatomic, readonly) NSUInteger objectThreadExecutionWidth;
@property (nonatomic, readonly) BOOL supportIndirectCommandBuffers;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                              archive:(nullable gm::native::mtl::MeshArchiveRequest *)archive
                                error:(NSError * _Nullable * _Nullable)error;

/* Metal names threadgroup sizes and object threadgroup memory at draw time but the ISA bakes them
 * in, so each new combination gets its own pipeline, compiled once and kept by the base. */
- (nullable GarnetNativeMeshRenderPipelineState *)gmPipelineForMeshThreads:(MTLSize)meshThreads
                                                            objectThreads:(MTLSize)objectThreads
                                                   objectThreadgroupBytes:(const uint32_t *)objectThreadgroupBytes
                                                                    error:(NSError * _Nullable * _Nullable)error;

- (const gm_native_gfx_pipeline_state_t &)gmGfxPipelineState;
- (const gm_native_gfx_pipeline_state_t &)gmPass1GfxPipelineState;
- (BOOL)gmHasPass1Pipeline;
- (const gm::native::MeshDispatchPlan &)gmBaseMeshPlan;
- (const gm_native_gfx_blend_state_t &)gmBlendForAttachment:(NSUInteger)index;
- (BOOL)gmHasFragmentStage;
- (void)gmWriteInlineSamplers:(void *)table fragment:(BOOL)fragment;
- (BOOL)gmMeshUsesStageTable;
- (BOOL)gmFsUsesStageTable;
- (uint8_t)gmFsInlineCount;
- (uint8_t)gmFsInlineSlot:(uint8_t)i;
- (uint32_t)gmMaxVertexAmplificationCount;
- (BOOL)gmAlphaToCoverage;
- (BOOL)gmAlphaToOne;
- (BOOL)gmFsUsesDiscard;
- (BOOL)gmFsWritesDepth;
- (BOOL)gmFsWritesStencil;
- (uint32_t)gmMeshThreadsX;
- (uint32_t)gmMeshThreadsY;
- (uint32_t)gmMeshThreadsZ;
- (uint32_t)gmMaxOutputVertices;
- (uint32_t)gmMaxOutputPrimitives;
- (uint32_t)gmMeshLdsBytes;
- (uint32_t)gmMaxScratchBytesPerWave;
- (BOOL)gmNeedsScratchRing;
- (gm::native::MeshOutputTopology)gmOutputTopology;
- (BOOL)gmHasObjectStage;
- (const gm::native::NativeGfxDrawCall::TaskShaderState &)gmTaskShaderState;
- (BOOL)gmObjectUsesStageTable;
- (void)gmWriteObjectInlineSamplers:(void *)table;
- (uint32_t)gmObjectThreadsX;
- (uint32_t)gmObjectThreadsY;
- (uint32_t)gmObjectThreadsZ;
- (uint32_t)gmPayloadMemoryLength;
- (uint32_t)gmObjectLdsBytes;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_MESH_H */
