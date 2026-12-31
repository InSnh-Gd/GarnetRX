/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_mtl4.h - Internal (hidden-visibility) pure-native Metal 4
 * core classes (MTL4CommandQueue, MTL4CommandAllocator, MTL4CommandBuffer,
 * MTL4ArgumentTable, MTL4Compiler, MTL4ComputeCommandEncoder, MTLTensor,
 * MTL4CounterHeap) backed by gm_native_mtl4.*, gm_native_ai_wmma.*, and
 * NativeComputeRunner on GFX12 MES 12.1 UMQ.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_MTL4_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_MTL4_H

#import "gm_native_objc_objects.h"
#import "gm_native_objc_shell.h"

#include "gm_native_mtl4.h"

NS_ASSUME_NONNULL_BEGIN

@class GarnetNativeTensor;
@class GarnetNativeMTL4ArgumentTable;
@class GarnetNativeMTL4CommandAllocator;
@class GarnetNativeMTL4CommandBuffer;
@class GarnetNativeMTL4CommandQueue;
@class GarnetNativeMTL4Compiler;
@class GarnetNativeMTL4ComputeCommandEncoder;
@class GarnetNativeMTL4CounterHeap;

__attribute__((visibility("hidden")))
@interface GarnetNativeTensor : NSObject

@property (nonatomic, readonly, nullable) GarnetNativeBuffer *buffer;
@property (nonatomic, readonly) GarnetNativeBuffer *gmBacking;
/* The 272-byte descriptor behind gpuResourceID, for shaders that read the tensor through a buffer slot. */
@property (nonatomic, readonly, nullable) GarnetNativeBuffer *gmDescriptorBuffer;
- (void)gmSetStandalone;
@property (nonatomic, readonly) NSUInteger offset;
@property (nonatomic, readonly) NSInteger dataType;
@property (nonatomic, readonly) NSUInteger usage;
@property (nonatomic, readonly) NSUInteger rank;
@property (nonatomic, readonly) MTLResourceID gpuResourceID;
@property (nonatomic, readonly) uint64_t gpuAddress;
@property (nonatomic, copy, nullable) NSString *label;

- (const gm::native::NativeTensorGpuDescriptor &)gmTensorDescriptor;
- (NSUInteger)gmExtentAtDimension:(NSUInteger)dim;
- (NSUInteger)gmStrideElementsAtDimension:(NSUInteger)dim;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4ArgumentTable : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (void)setAddress:(uint64_t)gpuAddress atIndex:(NSUInteger)bindingIndex;
- (void)setResource:(MTLResourceID)resourceID atBufferIndex:(NSUInteger)bindingIndex;
- (void)setTexture:(MTLResourceID)resourceID atIndex:(NSUInteger)bindingIndex;
- (void)setSamplerState:(MTLResourceID)resourceID atIndex:(NSUInteger)bindingIndex;
- (const gm::native::NativeMtl4ArgumentTable &)gmTable;
- (nullable GarnetNativeBuffer *)gmBufferAtIndex:(NSUInteger)index;
- (nullable id)gmTextureAtIndex:(NSUInteger)index;
- (nullable id)gmSamplerAtIndex:(NSUInteger)index;
- (nullable GarnetNativeTensor *)gmTensorAtIndex:(NSUInteger)index;
- (uint64_t)gmTextureIDAtIndex:(NSUInteger)bindingIndex;
- (uint64_t)gmSamplerIDAtIndex:(NSUInteger)bindingIndex;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4CommandAllocator : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly) uint64_t allocatedSize;
@property (nonatomic, copy, nullable) NSString *label;

- (void)reset;
- (BOOL)gmAllocateBytes:(const void *)bytes
                 length:(uint64_t)length
              alignment:(uint64_t)alignment
               outGpuVA:(uint64_t &)outGpuVA
                  error:(NSError * _Nullable * _Nullable)error;
- (uint64_t)gmUsedBytes;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4CounterHeap : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly) NSUInteger count;
@property (nonatomic, readonly) NSUInteger type;
@property (nonatomic, copy, nullable) NSString *label;

- (void)invalidateCounterRange:(NSRange)range;
- (nullable NSData *)resolveCounterRange:(NSRange)range;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4Compiler : NSObject

@property (nonatomic, strong, nullable) id gmSerializer;

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable id)newLibraryWithDescriptor:(id)descriptor
                                  error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newComputePipelineStateWithDescriptor:(id)descriptor
                                 compilerTaskOptions:(nullable id)compilerTaskOptions
                                               error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newComputePipelineStateWithDescriptor:(id)descriptor
                         dynamicLinkingDescriptor:(nullable id)dynamicLinkingDescriptor
                              compilerTaskOptions:(nullable id)compilerTaskOptions
                                            error:(NSError * _Nullable * _Nullable)error;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4ComputeCommandEncoder : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (void)setComputePipelineState:(id)pipelineState;
- (void)setArgumentTable:(nullable id)argumentTable;
- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size;
- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin;
- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage;
- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin;
- (void)updateFence:(id)fence afterEncoderStages:(NSUInteger)stages;
- (void)waitForFence:(id)fence beforeEncoderStages:(NSUInteger)stages;
- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value;
- (void)endEncoding;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4CommandBuffer : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, nullable) NSError *error;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable GarnetNativeCommandBuffer *)gmInnerCommandBuffer;
- (nullable GarnetNativeCommandBuffer *)gmRecordingBuffer;
- (void)gmNotePassOptions:(NSUInteger)options;
- (const std::vector<NSUInteger> &)gmPassOptions;
- (void)beginCommandBufferWithAllocator:(id)allocator;
- (void)beginCommandBufferWithAllocator:(id)allocator options:(nullable id)options;
- (nullable id)computeCommandEncoder;
- (void)useResidencySet:(id)residencySet;
- (void)useResidencySets:(const id _Nonnull __unsafe_unretained * _Nonnull)sets count:(NSUInteger)count;
- (void)endCommandBuffer;

/* Honest diagnostic accessors matching test-metal4-gemm.m probes. */
- (NSString *)rdna4LastQueueFamily;
- (NSUInteger)rdna4LastSegmentCount;
- (uint32_t)gmLastWmmaDispatchCount;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4CommandQueue : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;
/* Where commit feedback handlers run; nil leaves them on the completion thread. */
- (void)gmSetFeedbackQueue:(nullable dispatch_queue_t)queue;
- (nullable GarnetNativeCommandQueue *)gmBackingQueue;

- (void)addResidencySet:(id)set;
- (void)removeResidencySet:(id)set;
- (void)addResidencySets:(const id _Nonnull __unsafe_unretained * _Nonnull)sets count:(NSUInteger)count;
- (void)removeResidencySets:(const id _Nonnull __unsafe_unretained * _Nonnull)sets count:(NSUInteger)count;
/* Commits an empty command buffer, or one holding only what `encode` puts there. */
- (GarnetNativeCommandBuffer *)gmCommitQueueOperation:(nullable void (^)(GarnetNativeCommandBuffer *))encode;
- (void)gmWaitUntilIdle;
- (void)commit:(id _Nonnull const * _Nonnull)commandBuffers count:(NSUInteger)count;
- (void)commit:(id _Nonnull const * _Nonnull)commandBuffers
         count:(NSUInteger)count
       options:(nullable id)options;
- (void)signalEvent:(id)event value:(uint64_t)value;
- (void)waitForEvent:(id)event value:(uint64_t)value;
- (NSString *)rdna4LastSubmittedQueue;

@end

@interface GarnetDevice (GarnetM5Mtl4)
- (nullable id)newMTL4CommandQueue;
- (nullable id)newMTL4CommandQueueWithDescriptor:(nullable id)descriptor
                                           error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newCommandAllocator;
- (nullable id)newCommandAllocatorWithDescriptor:(nullable id)descriptor
                                           error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newCommandBuffer;
- (nullable id)newArgumentTableWithDescriptor:(id)descriptor
                                        error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newCompilerWithDescriptor:(nullable id)descriptor
                                   error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newTensorWithDescriptor:(id)descriptor
                                 error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newCounterHeapWithDescriptor:(id)descriptor
                                      error:(NSError * _Nullable * _Nullable)error;
/* A WMMA pipeline for a recognized matmul kernel; nil without error for any other function. */
- (nullable id)gmNewMtl4WmmaPipelineForFunction:(id)function error:(NSError * _Nullable * _Nullable)error;
/* Direct pure-native Metal 4 tensor GEMM helper (used by test_native_m5_real_apps_live.mm). */
- (nullable id)gmNewMtl4WmmaGemmPipelineWithDtypeTag:(uint8_t)dtypeTag
                                              transA:(BOOL)transA
                                              transB:(BOOL)transB
                                      aligned64x64x32:(BOOL)aligned
                                          tile128x128:(BOOL)tile128
                                           outputFp32:(BOOL)outputFp32
                                                error:(NSError * _Nullable * _Nullable)error;
@end

@interface GarnetNativeBuffer (GarnetM5Mtl4)
- (nullable id)newTensorWithDescriptor:(id)descriptor
                                offset:(NSUInteger)offset
                                 error:(NSError * _Nullable * _Nullable)error;
@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_MTL4_H */
