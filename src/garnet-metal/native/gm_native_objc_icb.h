/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_icb.h - Pure-native Metal 3 Indirect Command Buffer and
 * Argument Encoder ObjC objects (hidden visibility).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_ICB_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_ICB_H

#import "gm_native_objc_objects.h"

namespace gm::native::mtl { struct ArgumentLayout; }

NS_ASSUME_NONNULL_BEGIN

__attribute__((visibility("hidden")))
@interface GarnetNativeIndirectCommandBuffer : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly) NSUInteger size;
@property (nonatomic, readonly) MTLStorageMode storageMode;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id _Nullable)descriptor
                      maxCommandCount:(NSUInteger)maxCount
                              options:(NSUInteger)options
                                error:(NSError * _Nullable * _Nullable)error;

- (uint64_t)gmGpuAddress;
- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore;
- (uint32_t)gmCommandTypes;
- (uint32_t)gmMaxCommandCount;
- (uint32_t)gmMaxKernelBufferBindCount;
- (uint32_t)gmMaxVertexBufferBindCount;
- (uint32_t)gmMaxFragmentBufferBindCount;
/* Above 65536 commands the slots live in host memory and are copied per execution. */
- (BOOL)gmIsSparse;
/* Set once something lets GPU work write commands: the address stored in an argument
 * buffer, or a blit that resets or fills it. It never goes back. */
- (void)gmMarkGpuWritable;
- (BOOL)gmMayBeGpuWritten;
- (void)gmCopySparseSlots:(NSRange)range to:(void *)destination;
- (BOOL)gmSparseSlot:(NSUInteger)index into:(void *)destination;
- (uint32_t)gmSlotStrideBytes;
- (BOOL)gmInheritPipelineState;
- (BOOL)gmInheritBuffers;
- (uint64_t)rdna4ICBCPUReadbackCount;
- (nullable void *)gmCpuSlotAtIndex:(NSUInteger)index;
/* CPU-recorded draws whose buffers a slot's addresses cannot carry: patch draws,
 * and indexed draws of buffers that also take patch commands. */
- (void)gmSetRecordedDraw:(nullable id)draw atIndex:(NSUInteger)index;
- (nullable id)gmRecordedDrawAtIndex:(NSUInteger)index;
- (BOOL)gmHasRecordedPatches;
/* Copy commands on the CPU, recorded patch draws included. The layouts must match. */
- (void)gmHostCopyFrom:(GarnetNativeIndirectCommandBuffer *)source
                 range:(NSRange)range
                    at:(NSUInteger)destinationIndex;
- (void)resetWithRange:(NSRange)range;
- (void)gmRecordDeferredError:(NSError *)error;
- (nullable NSError *)gmDeferredError;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeIndirectComputeCommand : NSObject
- (instancetype)initWithCommandBuffer:(GarnetNativeIndirectCommandBuffer *)icb
                                index:(NSUInteger)index;
@end

__attribute__((visibility("hidden")))
@interface GarnetNativeArgumentEncoder : NSObject
- (nullable instancetype)initWithLayout:(std::shared_ptr<const gm::native::mtl::ArgumentLayout>)layout
                                 device:(GarnetDevice *)device;
@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_ICB_H */
