/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_log.h - MTLLogState: what shaders write with os_log.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_LOG_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_LOG_H

#import "gm_native_objc_objects.h"

NS_ASSUME_NONNULL_BEGIN

__attribute__((visibility("hidden")))
API_AVAILABLE(macos(15.0))
@interface GarnetNativeLogState : NSObject <MTLLogState>
- (nullable instancetype)initWithDevice:(GarnetDevice *)device
                             bufferSize:(NSInteger)bufferSize
                                  level:(MTLLogLevel)level
                                  error:(NSError * _Nullable * _Nullable)error;
@property (nonatomic, readonly) GarnetDevice *device;
/* An empty buffer for one command buffer; nil when the state logs nothing. */
- (nullable GarnetNativeBuffer *)gmTakeBuffer;
/* Prints what the GPU wrote and makes the buffer available again. */
- (void)gmDrainBuffer:(GarnetNativeBuffer *)buffer;
@end

/* The log state MTL_LOG_LEVEL, MTL_LOG_BUFFER_SIZE and MTL_LOG_TO_STDERR ask for, or nil. */
id _Nullable gm_environment_log_state(GarnetDevice *device);

/* Records name strings by key: remember the constants of AIR code (bitcode or a metallib) that logs. */
void gm_register_log_strings(const void * _Nullable code, size_t size);

@interface GarnetNativeCommandBuffer (ShaderLog)
/* Before the first encoder. Raises for the log state of another device. */
- (void)gmSetLogState:(nullable id)state;
@end

NS_ASSUME_NONNULL_END

#endif
