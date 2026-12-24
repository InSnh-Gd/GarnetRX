/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_vft.h - Hidden-visibility Objective-C++
 * MTLFunctionHandle and MTLVisibleFunctionTable backed by a CPU-mapped
 * "GVFT" runtime remap BO for dynamic slot swaps, nil slots, and OOB safety
 * across both Compute and Fragment pipelines. Zero Vulkan / zero SPIR-V.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_VFT_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_VFT_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_objc_objects.h"
#include "gm_native_vft_pure.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

__attribute__((visibility("hidden")))
@interface GarnetNativeFunctionHandle : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy) NSString *name;
@property (nonatomic, readonly) MTLFunctionType functionType;

- (instancetype)initWithDevice:(GarnetDevice *)device
                          name:(NSString *)name
                  functionType:(MTLFunctionType)functionType
                   targetIndex:(uint32_t)targetIndex
                    ownerToken:(const void *)ownerToken;

- (uint32_t)gmTargetIndex;
- (const void *)gmOwnerToken;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeVisibleFunctionTable : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;
@property (nonatomic, readonly) MTLResourceID gpuResourceID API_AVAILABLE(macos(13.0));

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                        functionCount:(NSUInteger)functionCount
                          targetCount:(uint32_t)targetCount
                           ownerToken:(const void *)ownerToken
                                error:(NSError * _Nullable * _Nullable)error;

- (void)setFunction:(nullable id)function atIndex:(NSUInteger)index;
- (void)setFunctions:(const id _Nullable __unsafe_unretained * _Nullable)functions
           withRange:(NSRange)range;
- (void)setBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBuffers:(const id _Nullable __unsafe_unretained * _Nullable)buffers
           offsets:(const NSUInteger * _Nullable)offsets
         withRange:(NSRange)range;

- (uint64_t)gmBaseGpuVA;
- (uint64_t)gmByteSize;
- (uint32_t)gmFunctionCount;
- (const void *)gmOwnerToken;
/* The pipeline's linked functions, to resolve handles that came from the device. */
- (void)gmSetTargetNames:(const std::vector<std::string> &)names;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_VFT_H */
