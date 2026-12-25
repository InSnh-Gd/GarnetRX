/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_rt.h - Hidden-visibility Objective-C++
 * MTLAccelerationStructure, MTLAccelerationStructureCommandEncoder, and lazy
 * ABI-v2 bvh8_gfx12.gmnirb1 runtime loader backed by GFX12 Wave64 compute
 * shaders on NativeComputeRunner. Zero Vulkan / zero SPIR-V.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RT_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RT_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_objc_objects.h"
#include "gm_native_objc_counters.h"
#include "gm_native_rt_accel_pure.h"
#include "gm_native_rt_bvh8.h"
#include "gm_native_rt_cm_pure.h"

#include <cstdint>
#include <memory>

NS_ASSUME_NONNULL_BEGIN

@class GarnetDevice;
@class GarnetNativeAccelerationStructure;
@class GarnetNativeAccelerationStructureCommandEncoder;

__attribute__((visibility("hidden")))
@interface GarnetNativeRtBundleRuntime : NSObject

+ (BOOL)hasValidBundleForCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core;
+ (nullable GarnetNativeRtBundleRuntime *)sharedRuntimeForCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                                                         error:(NSError * _Nullable * _Nullable)error;

- (BOOL)ensureKernelForPass:(gm::native::NativeRtBvh8Pass)pass
                  outKernel:(gm::native::NativeCompiledKernel &)outKernel
                      error:(NSError * _Nullable * _Nullable)error;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeAccelerationStructure : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;
@property (nonatomic, readonly) NSUInteger size;
@property (nonatomic, readonly) NSUInteger allocatedSize;
@property (nonatomic, readonly) MTLResourceID gpuResourceID API_AVAILABLE(macos(13.0));

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                 size:(NSUInteger)size
                                error:(NSError * _Nullable * _Nullable)error;

/* Placed in an MTLHeap: bo is a range of the heap's backing BO, released by handle. */
- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                 size:(NSUInteger)size
                                 heap:(id)heap
                                   bo:(const gm::native::NativeBuffer &)bo
                               offset:(NSUInteger)offset
                           heapHandle:(uint64_t)handle;

- (uint64_t)gmBaseGpuVA;
- (uint64_t)gmSidecarGpuVA;
- (uint64_t)gmSidecarSize;
- (void)gmSetSidecarBo:(const gm::native::NativeBuffer &)bo;
/* Caller must hold core->runnerMutex and free the returned old BO if bo_opaque != nullptr. */
- (gm::native::NativeBuffer)gmSwapSidecarBoLocked:(const gm::native::NativeBuffer &)bo;
- (BOOL)gmBuilt;
- (BOOL)gmRefittable;
- (BOOL)gmCompacted;
- (gm::native::NativeRtAsLevel)gmLevel;
- (uint32_t)gmLeafNodeCount;
- (uint64_t)gmResultBytes;
- (uint64_t)gmCompactedSize;
- (uint32_t)gmCopyDispatchSizeX;
- (uint32_t)gmUpdateDispatchSizeX;
- (uint32_t)gmNestingDepth;
- (void)gmSetNestingDepth:(uint32_t)depth;
- (nullable NSArray<GarnetNativeAccelerationStructure *> *)gmRetainedSidecarChildren;
- (void)gmSetRetainedSidecarChildren:(nullable NSArray<GarnetNativeAccelerationStructure *> *)children;
- (nullable NSHashTable<GarnetNativeAccelerationStructure *> *)gmChildStructures;
- (void)gmSetChildStructures:(nullable NSHashTable<GarnetNativeAccelerationStructure *> *)children;
- (void)gmSetBuilt:(BOOL)built
        refittable:(BOOL)refittable
         compacted:(BOOL)compacted
             level:(gm::native::NativeRtAsLevel)level
     leafNodeCount:(uint32_t)leafNodeCount
       resultBytes:(uint64_t)resultBytes
     compactedSize:(uint64_t)compactedSize
       copyGroupsX:(uint32_t)copyGroupsX
     updateThreads:(uint32_t)updateThreads;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeAccelerationStructureCommandEncoder : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                                        device:(GarnetDevice *)device;
- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples;

- (void)buildAccelerationStructure:(id)accelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                     scratchBuffer:(id)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset;

- (void)refitAccelerationStructure:(id)sourceAccelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(nullable id)destinationAccelerationStructure
                     scratchBuffer:(id)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset;

- (void)refitAccelerationStructure:(id)sourceAccelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(nullable id)destinationAccelerationStructure
                     scratchBuffer:(id)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset
                           options:(NSUInteger)options;

- (void)copyAccelerationStructure:(id)sourceAccelerationStructure
          toAccelerationStructure:(id)destinationAccelerationStructure;

- (void)writeCompactedAccelerationStructureSize:(id)accelerationStructure
                                       toBuffer:(id)buffer
                                         offset:(NSUInteger)offset;

- (void)writeCompactedAccelerationStructureSize:(id)accelerationStructure
                                       toBuffer:(id)buffer
                                         offset:(NSUInteger)offset
                                   sizeDataType:(MTLDataType)sizeDataType;

- (void)copyAndCompactAccelerationStructure:(id)sourceAccelerationStructure
                    toAccelerationStructure:(id)destinationAccelerationStructure;

- (void)useResource:(id)resource usage:(MTLResourceUsage)usage;
- (void)useResources:(const id _Nonnull __unsafe_unretained * _Nonnull)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage;
- (void)useHeap:(id)heap;
- (void)useHeaps:(const id _Nonnull __unsafe_unretained * _Nonnull)heaps
           count:(NSUInteger)count;
- (void)updateFence:(id)fence;
- (void)waitForFence:(id)fence;
- (void)sampleCountersInBuffer:(id)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier;
- (void)endEncoding;

@end

/* Lets a resource ID stored in Metal 4 / indirect instance data be resolved back to its structure. */
void gm_mtl4_register_acceleration_structure(id structure, uint64_t resourceID);
id _Nullable gm_mtl4_structure_for_id(GarnetDevice *device, uint64_t resourceID);

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RT_H */
