/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_sync.h - Hidden-visibility Objective-C++ MTLEvent,
 * MTLSharedEvent, and MTLFence backed by monotonic TimelineEventState and
 * FenceState with real MTLSharedEventListener dispatch-queue notifications
 * and bounded finite-timeout waits.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_SYNC_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_SYNC_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_mtl_heap_sync_state.h"
#include "gm_native_sync.h"

#include <cstdint>

NS_ASSUME_NONNULL_BEGIN

@class GarnetDevice;

__attribute__((visibility("hidden")))
@interface GarnetNativeEvent : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (instancetype)initWithDevice:(GarnetDevice *)device initialValue:(uint64_t)initialValue;

/* Internal pure-native timeline hooks (hidden). */
- (uint64_t)gmEventID;
- (uint64_t)gmSignaledValue;
- (void)gmAdvanceCachedSignaled:(uint64_t)value;
- (BOOL)gmSignalValue:(uint64_t)value error:(NSError * _Nullable * _Nullable)error;
- (gm::native::mtl::EventWaitResult)gmWaitForValue:(uint64_t)value
                                         timeoutMS:(uint64_t)timeoutMS
                                             error:(NSError * _Nullable * _Nullable)error;
- (void)gmPoisonWithReason:(NSString *)reason;

/* Optional kernel 64-bit timeline syncobj + 'GRTL' RO page binding (hidden). */
- (BOOL)gmBindKernelTimeline:(const gm::native::NativeTimelineBackendOps &)ops
                      roPage:(nullable const gm::native::NativeTimelineRoPage *)roPage
                       error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmHasKernelTimeline;
- (nullable gm::native::NativeTimelineEvent *)gmKernelTimelineEvent;
- (void)gmSyncFromKernelTimeline;
- (void)gmSyncFromKernelTimelineLive:(BOOL)forceLiveQuery;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeSharedEvent : GarnetNativeEvent

@property (nonatomic, assign) uint64_t signaledValue;

- (void)notifyListener:(MTLSharedEventListener *)listener
               atValue:(uint64_t)value
                 block:(MTLSharedEventNotificationBlock)block;
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds;
/* The system event other processes see; signals travel both ways once it is bound. */
- (nullable id<MTLSharedEvent>)gmSystemEvent;
- (void)gmBindSystemEvent:(id<MTLSharedEvent>)system;

@end

__attribute__((visibility("hidden")))
@interface GarnetNativeFence : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, copy, nullable) NSString *label;

- (instancetype)initWithDevice:(GarnetDevice *)device;

/* Internal monotonic fence ordering hooks (hidden). */
- (uint64_t)gmReserveNextGeneration;
- (uint64_t)gmPendingGeneration;
- (uint64_t)gmCompletedGeneration;
- (void)gmMarkCompletedGeneration:(uint64_t)gen;
- (gm::native::mtl::EventWaitResult)gmWaitForGeneration:(uint64_t)targetGen
                                              timeoutMS:(uint64_t)timeoutMS
                                                  error:(NSError * _Nullable * _Nullable)error;
- (void)gmPoisonWithReason:(NSString *)reason;
/* The queue that submitted the work which updates the fence to a generation. */
- (void)gmNoteSubmittedGeneration:(uint64_t)gen onQueue:(nullable id)queue;
- (BOOL)gmSubmittedGeneration:(uint64_t)gen onQueue:(id)queue;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_SYNC_H */
