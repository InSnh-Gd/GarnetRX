/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_dynlib.h - Hidden-visibility Objective-C++ MTLDynamicLibrary
 * backed by the pure-native '.grdl' v1 codec and safe O_NOFOLLOW file I/O.
 * Gated off by default until live RX 9060 XT verification passes
 * (GARNET_NATIVE_DYNLIB=1; always NO in WindowServer). Zero Vulkan / zero SPIR-V.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_DYNLIB_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_DYNLIB_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "gm_native_dynlib_pure.h"
#include "gm_native_objc_objects.h"

#include <memory>
#include <string>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

__attribute__((visibility("hidden")))
@interface GarnetNativeDynamicLibrary : NSObject

@property (nonatomic, readonly, nullable, weak) GarnetDevice *device;
@property (nonatomic, readonly, copy) NSString *installName;
@property (nonatomic, copy, nullable) NSString *label;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                              library:(id)library
                                error:(NSError * _Nullable * _Nullable)error;

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                  url:(NSURL *)url
                                error:(NSError * _Nullable * _Nullable)error;

- (BOOL)serializeToURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error;

- (const gm::native::dynlib::DynlibContainer &)gmContainer;
- (BOOL)gmExportsSymbol:(NSString *)symbol;
- (BOOL)gmResolveSymbol:(NSString *)symbol
             outBitcode:(std::vector<uint8_t> &)outBitcode
           outEntryName:(std::string &)outEntryName;

+ (NSError *)gmDynlibError:(NSInteger)code detail:(NSString *)detail;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_DYNLIB_H */
