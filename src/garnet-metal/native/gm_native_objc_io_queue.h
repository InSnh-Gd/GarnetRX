/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_io_queue.h - Hidden-visibility Objective-C++ Metal 3 Fast I/O
 * objects (MTLIOFileHandle, MTLIOCommandQueue, MTLIOCommandBuffer) backed by
 * pure-native pread(), gm_native_io_queue_pure.h, GarnetNativeSharedEvent, and
 * native blit command encoder staging uploads (zero Vulkan / zero SPIR-V).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_IO_QUEUE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_IO_QUEUE_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_io_queue_pure.h"
#include "gm_native_objc_objects.h"

#include <cstdint>
#include <memory>

NS_ASSUME_NONNULL_BEGIN

@class GarnetDevice;
@class GarnetNativeIOFileHandle;
@class GarnetNativeIOCommandQueue;
@class GarnetNativeIOCommandBuffer;

__attribute__((visibility("hidden")))
@interface GarnetNativeIOFileHandle : NSObject

@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithDevice:(GarnetDevice *)device
                                    url:(NSURL *)url
                      compressionMethod:(NSInteger)method
                             compressed:(BOOL)compressed
                                  error:(NSError * _Nullable * _Nullable)error;

- (nullable GarnetDevice *)gmDevice;
- (uint64_t)gmFileSize;
- (int)gmFileDescriptor;
- (BOOL)gmReadInto:(void *)dst
              size:(size_t)size
            offset:(uint64_t)offset
             error:(NSError * _Nullable * _Nullable)error;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeIOCommandQueue : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable id)commandBuffer;
- (nullable id)commandBufferWithUnretainedReferences;
- (void)enqueueBarrier;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeIOCommandBuffer : NSObject

@property (nonatomic, copy, nullable) NSString *label;
@property (nonatomic, readonly) BOOL retainedReferences;
@property (nonatomic, readonly) MTLIOStatus status API_AVAILABLE(macos(13.0));
@property (nonatomic, readonly, nullable) NSError *error;

- (void)addCompletedHandler:(void (^)(id commandBuffer))block;
- (void)loadBytes:(void *)pointer
             size:(NSUInteger)size
     sourceHandle:(id)sourceHandle
sourceHandleOffset:(NSUInteger)sourceHandleOffset;
- (void)loadBuffer:(id)buffer
            offset:(NSUInteger)offset
              size:(NSUInteger)size
      sourceHandle:(id)sourceHandle
sourceHandleOffset:(NSUInteger)sourceHandleOffset;
- (void)loadTexture:(id)texture
              slice:(NSUInteger)slice
              level:(NSUInteger)level
               size:(MTLSize)size
  sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
  destinationOrigin:(MTLOrigin)destinationOrigin
       sourceHandle:(id)sourceHandle
 sourceHandleOffset:(NSUInteger)sourceHandleOffset;
- (void)copyStatusToBuffer:(id)buffer offset:(NSUInteger)offset;
- (void)addBarrier;
- (void)waitForEvent:(id)event value:(uint64_t)value;
- (void)signalEvent:(id)event value:(uint64_t)value;
- (void)pushDebugGroup:(NSString *)string;
- (void)popDebugGroup;
- (void)enqueue;
- (void)commit;
- (void)tryCancel;
- (void)waitUntilCompleted;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_IO_QUEUE_H */
