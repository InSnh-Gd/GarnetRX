/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_binary_archive.h - Hidden-visibility Objective-C++
 * MTLBinaryArchive backed by "GRBA" v4 multi-entry containers
 * (gm_native_binary_archive_pure.h). Zero Vulkan, zero SPIR-V, zero mmap.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_BINARY_ARCHIVE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_BINARY_ARCHIVE_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_binary_archive_pure.h"
#include "gm_native_objc_objects.h"

#include <memory>

NS_ASSUME_NONNULL_BEGIN

@class GarnetDevice;
@class GarnetNativeFunction;
@class GarnetNativeLibrary;

__attribute__((visibility("hidden")))
@interface GarnetNativeBinaryArchive : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

+ (BOOL)gmArchiveEnvForCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                     outEnv:(gm::native::ba::ArchiveEnv &)outEnv
                      error:(NSError * _Nullable * _Nullable)error;

+ (NSError *)gmBinaryArchiveError:(NSInteger)code detail:(NSString *)detail;

+ (BOOL)gmBuildComputeKeyForFunction:(GarnetNativeFunction *)fn
                          supportIcb:(BOOL)supportIcb
                                 env:(const gm::native::ba::ArchiveEnv &)env
                              outKey:(gm::native::Sha256Digest &)outKey;

+ (BOOL)gmBuildRenderKeyForDescriptor:(MTLRenderPipelineDescriptor *)rpd
                                  env:(const gm::native::ba::ArchiveEnv &)env
                               outKey:(gm::native::Sha256Digest &)outKey;

+ (BOOL)gmBuildFunctionKeyForDescriptor:(MTLFunctionDescriptor *)fd
                                 baseFn:(GarnetNativeFunction *)baseFn
                                    env:(const gm::native::ba::ArchiveEnv &)env
                                 outKey:(gm::native::Sha256Digest &)outKey;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error;

- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                            error:(NSError * _Nullable * _Nullable)error;
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                           error:(NSError * _Nullable * _Nullable)error;
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
                                               error:(NSError * _Nullable * _Nullable)error;
- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
                                               error:(NSError * _Nullable * _Nullable)error API_AVAILABLE(macos(13.0));
- (BOOL)addFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                          library:(id<MTLLibrary>)library
                            error:(NSError * _Nullable * _Nullable)error;
- (BOOL)serializeToURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error;
- (BOOL)serializeToURL:(NSURL *)url
               options:(NSUInteger)options
                 error:(NSError * _Nullable * _Nullable)error;

/* JSON listing of the stored entries, for the pipeline data set serializer. */
- (nullable NSData *)gmPipelinesScriptWithError:(NSError * _Nullable * _Nullable)error;

/* Internal pure-native lookup hooks (hidden). */
- (BOOL)gmLookupComputePayloadForKey:(const gm::native::Sha256Digest &)key
                          outPayload:(gm::native::ba::ArchiveComputePayload &)outPayload;
- (BOOL)gmLookupRenderPayloadForKey:(const gm::native::Sha256Digest &)key
                         outPayload:(gm::native::ba::ArchiveRenderPayload &)outPayload;
- (BOOL)gmLookupMeshPayloadForKey:(const gm::native::Sha256Digest &)key
                       outPayload:(std::vector<uint8_t> &)outPayload;
- (BOOL)gmLookupFunctionPayloadForKey:(const gm::native::Sha256Digest &)key
                           outPayload:(gm::native::ba::ArchiveFunctionPayload &)outPayload;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_BINARY_ARCHIVE_H */
