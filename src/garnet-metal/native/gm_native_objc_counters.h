/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_counters.h - Pure-native Objective-C++ MTLCounter,
 * MTLCounterSet, and MTLCounterSampleBuffer backed by GFX12
 * RELEASE_MEM(TIMESTAMP) and SMUIO Golden TSC (zero Vulkan, zero fake CPU time).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_COUNTERS_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_COUNTERS_H

#import "gm_native_objc_objects.h"

#include "gm_native_counter_pure.h"

NS_ASSUME_NONNULL_BEGIN

__attribute__((visibility("hidden")))
@interface GarnetNativeCounter : NSObject
@property (nonatomic, readonly, copy) NSString *name;
- (instancetype)initWithName:(NSString *)name;
@end

__attribute__((visibility("hidden")))
@interface GarnetNativeCounterSet : NSObject
@property (nonatomic, readonly, copy) NSString *name;
@property (nonatomic, readonly, copy) NSArray<id<MTLCounter>> *counters;
- (nullable instancetype)initTimestampSet;
@end

__attribute__((visibility("hidden")))
@interface GarnetNativeCounterSampleBuffer : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy, nullable) NSString *label;
@property (nonatomic, readonly) NSUInteger sampleCount;
@property (nonatomic, readonly) MTLStorageMode storageMode;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id _Nullable)descriptor
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable NSData *)resolveCounterRange:(NSRange)range;
/* Blit resolves are allowed for private sample buffers too. */
- (nullable NSData *)gmResolveForBlit:(NSRange)range;

/* Internal recording/submit helpers (hidden). */
- (BOOL)gmValidateSampleIndex:(NSUInteger)sampleIndex
                     outGpuVA:(uint64_t &)outGpuVA
                        error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmPrepareSlotForSample:(NSUInteger)sampleIndex
                     timeoutNS:(uint64_t)timeoutNS
                         error:(NSError * _Nullable * _Nullable)error;
- (void)gmMarkSlotSampled:(NSUInteger)sampleIndex retireSeq:(uint64_t)seq;
- (void)gmMarkSlotSampled:(NSUInteger)sampleIndex gfxRetireSeq:(uint64_t)seq;

@end

namespace gm::native::mtl {

/* Query current honest counter caps from the live compute runner. */
NativeCounterCaps query_device_counter_caps(const std::shared_ptr<GarnetDeviceCore> &core);

/* Device-level MTLDevice counter selectors (hidden). */
NSArray<id<MTLCounterSet>> *device_counter_sets(
    const std::shared_ptr<GarnetDeviceCore> &core);

BOOL device_supports_counter_sampling(
    const std::shared_ptr<GarnetDeviceCore> &core,
    MTLCounterSamplingPoint point);

id _Nullable device_new_counter_sample_buffer(
    const std::shared_ptr<GarnetDeviceCore> &core,
    GarnetDevice *device,
    id _Nullable descriptor,
    NSError * _Nullable * _Nullable error);

void device_sample_timestamps(
    const std::shared_ptr<GarnetDeviceCore> &core,
    MTLTimestamp * _Nullable cpuTimestamp,
    MTLTimestamp * _Nullable gpuTimestamp);

/* Validate and extract start/end sample requests from a pass descriptor's
 * sampleBufferAttachments array. Unknown/invalid attachments fail closed. */
struct PassSampleRequest {
    GarnetNativeCounterSampleBuffer *sampleBuffer = nil;
    NSUInteger sampleIndex = 0u;
    uint64_t dstGpuVA = 0ull;
};

BOOL extract_pass_sample_attachments(
    id _Nullable passDescriptor,
    GarnetDevice * _Nullable device,
    std::vector<PassSampleRequest> &outStart,
    std::vector<PassSampleRequest> &outEnd,
    NSError * _Nullable * _Nullable error);

} // namespace gm::native::mtl

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_COUNTERS_H */
