/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_ift.h - Hidden-visibility Objective-C++
 * MTLIntersectionFunctionTable backed by the shared "GVFT" runtime remap BO
 * (0xFFFFFFFFu = empty/nil/OOB, 0xFFFFFFFEu = opaque triangle override).
 * Zero Vulkan / zero SPIR-V.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_IFT_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_IFT_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_objc_objects.h"
#include "gm_native_vft_pure.h"

#include <cstdint>
#include <memory>

NS_ASSUME_NONNULL_BEGIN

__attribute__((visibility("hidden")))
@interface GarnetNativeIntersectionFunctionTable : NSObject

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
- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature
                                                   atIndex:(NSUInteger)index;
- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature
                                                 withRange:(NSRange)range;
- (void)setBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBuffers:(const id _Nullable __unsafe_unretained * _Nullable)buffers
           offsets:(const NSUInteger * _Nullable)offsets
         withRange:(NSRange)range;

- (uint64_t)gmBaseGpuVA;
- (uint64_t)gmByteSize;
- (uint32_t)gmFunctionCount;
- (const void *)gmOwnerToken;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_IFT_H */
