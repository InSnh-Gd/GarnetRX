/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_shell.h - Pure-native Objective-C++ GarnetMetal.bundle
 * entrypoint facade backed directly by src/garnet-metal/native/ and
 * NativeMetal-AMD (MTLB/Bitcode/AIR -> NIR -> ACO -> GFX12 UMQ / SDMA 7.0).
 *
 * Only _OBJC_CLASS_$_GarnetDevice and _OBJC_METACLASS_$_GarnetDevice are
 * exported by the bundle; all helper ObjC classes and C++ / Mesa /
 * NativeMetal-AMD symbols remain hidden.
 * Any unimplemented Metal selector fails closed (returns nil / NO with an
 * NSError tagged UNSUPPORTED) and increments unsupported-selector telemetry.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_SHELL_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_SHELL_H

#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <stdint.h>

NS_ASSUME_NONNULL_BEGIN

#define GM_NATIVE_METAL_ERROR_DOMAIN @"org.garnet.metal.native"

typedef NS_ENUM(NSInteger, GMNativeMetalErrorCode) {
    GMNativeMetalErrorUnsupported     = 1,
    GMNativeMetalErrorInitFailed      = 2,
    GMNativeMetalErrorCompileFailed   = 3,
    GMNativeMetalErrorDispatchFailed  = 4,
    GMNativeMetalErrorInvalidArgument = 5,
};

/* Private Metal bases. MTLCopyAllDevices only instantiates subclasses of _MTLDevice, and the
 * inherited methods cover everything this backend has no own version of. */
@interface _MTLDevice : NSObject
@end
@interface MTLIOAccelDevice : _MTLDevice
- (nullable instancetype)initWithAcceleratorPort:(uint32_t)port;
- (nullable id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error;
@end

__attribute__((visibility("default")))
@interface GarnetDevice : MTLIOAccelDevice

- (nullable instancetype)initWithAcceleratorPort:(uint32_t)port error:(NSError * _Nullable * _Nullable)error;

/* MTLCopyAllDevices-compatible probe entrypoint for pure-native GarnetMetal. */
+ (NSArray<GarnetDevice *> *)copyAllDevices;

/* Initialize and return the default live RX 9000 / GFX12 device, or nil on error. */
+ (nullable GarnetDevice *)createDefaultDeviceWithError:(NSError * _Nullable * _Nullable)error;

/* GarnetNativeMetalProbe-style diagnostic snapshot of bundle + live GPU state. */
+ (NSDictionary<NSString *, id> *)probeInfoWithError:(NSError * _Nullable * _Nullable)error;

@property (nonatomic, readonly, getter=isReady) BOOL ready;
@property (nonatomic, readonly, copy) NSString *name;
@property (nonatomic, readonly) uint64_t registryID;
@property (nonatomic, readonly, getter=isLowPower) BOOL lowPower;
@property (nonatomic, readonly, getter=isHeadless) BOOL headless;
@property (nonatomic, readonly, getter=isRemovable) BOOL removable;
@property (nonatomic, readonly) BOOL hasUnifiedMemory;
@property (nonatomic, readonly) uint64_t recommendedMaxWorkingSetSize;
@property (nonatomic, readonly) MTLSize maxThreadsPerThreadgroup;
@property (nonatomic, readonly) uint64_t unsupportedSelectorCalls;

/* Honest capability query driven by live subsystem readiness flags.
 * Apple* families always return NO; Metal4 always returns NO in WindowServer.
 * GARNET_NATIVE_CAP_OVERRIDE=1 (default OFF; ignored in WindowServer) is
 * strictly diagnostic-only for isolated real-app gap probing. */
- (BOOL)supportsRaytracing;
- (BOOL)supportsRaytracingFromRender;
- (BOOL)supportsFunctionPointers;
- (BOOL)supportsFunctionPointersFromRender;
- (BOOL)supportsDynamicLibraries;
- (BOOL)supportsRenderDynamicLibraries;
- (BOOL)supportsPrimitiveMotionBlur;
- (nullable id)newDynamicLibrary:(id)library error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newDynamicLibraryWithURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error;
- (NSUInteger)currentAllocatedSize;

/* Pure-native BVH8 memory sizing and allocation for primitive/instance descriptors. */
- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor;
- (nullable id)newAccelerationStructureWithSize:(NSUInteger)size;

- (NSUInteger)sparseTileSizeInBytes;
- (NSUInteger)sparseTileSizeInBytesForSparsePageSize:(MTLSparsePageSize)pageSize API_AVAILABLE(macos(13.0));
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount;
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount
                          sparsePageSize:(MTLSparsePageSize)pageSize API_AVAILABLE(macos(13.0));
- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily;

/* Honest GPU timestamp counter selectors (backed by GFX12 RELEASE_MEM(TIMESTAMP)
 * and SMUIO Golden TSC; fail closed when unsupported or GARNET_NATIVE_COUNTERS=0). */
- (NSArray<id<MTLCounterSet>> *)counterSets;
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint;
- (nullable id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:(MTLCounterSampleBufferDescriptor *)descriptor
                                                                     error:(NSError * _Nullable * _Nullable)error;
- (void)sampleTimestamps:(MTLTimestamp *)cpuTimestamp gpuTimestamp:(MTLTimestamp *)gpuTimestamp;
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count;

/* Detailed pure-native device, BAR, subsystem, and telemetry snapshot. */
- (NSDictionary<NSString *, id> *)deviceInfoDictionary;

/*
 * Compile a real LLVM/AIR compute kernel bitcode buffer through NativeMetal-AMD
 * (bitcode -> AIR metadata -> NIR -> ACO -> GFX12 ISA) and execute a 64-element
 * float vector-add dispatch directly on live Garnet.kext UMQ.
 */
- (BOOL)runAirVecAddSmokeWithBitcode:(NSData *)bitcode
                           entryName:(NSString *)entryName
                          outDetails:(NSDictionary<NSString *, id> * _Nullable * _Nullable)outDetails
                               error:(NSError * _Nullable * _Nullable)error;

- (BOOL)runAirVecAddSmokeWithBitcode:(NSData *)bitcode
                           entryName:(NSString *)entryName
                               error:(NSError * _Nullable * _Nullable)error;

/*
 * Implemented pure-native Metal Compute + Buffer + Library + Blit selectors.
 */
- (nullable id)newCommandQueue;
- (nullable id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCommandBufferCount;
- (nullable id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (nullable id)newBufferWithBytes:(const void *)pointer
                           length:(NSUInteger)length
                          options:(MTLResourceOptions)options;
- (nullable id)newLibraryWithData:(dispatch_data_t)data
                            error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newLibraryWithURL:(NSURL *)url
                           error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newLibraryWithFile:(NSString *)filepath
                            error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newComputePipelineStateWithFunction:(id)computeFunction
                                             error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newComputePipelineStateWithFunction:(id)computeFunction
                                           options:(MTLPipelineOption)options
                                        reflection:(MTLAutoreleasedComputePipelineReflection _Nullable * _Nullable)reflection
                                             error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                             options:(MTLPipelineOption)options
                                          reflection:(MTLAutoreleasedComputePipelineReflection _Nullable * _Nullable)reflection
                                               error:(NSError * _Nullable * _Nullable)error;

/*
 * Implemented pure-native Metal Texture, Sampler, DepthStencil, Render,
 * IOSurface, and Drawable selectors.
 */
- (nullable id)newTextureWithDescriptor:(id)descriptor;
- (nullable id)newTextureWithDescriptor:(id)descriptor
                              iosurface:(IOSurfaceRef)iosurface
                                  plane:(NSUInteger)plane;
- (nullable id)newSamplerStateWithDescriptor:(id)descriptor;
- (nullable id)newDepthStencilStateWithDescriptor:(id)descriptor;
- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor
                                              error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor
                                            options:(MTLPipelineOption)options
                                         reflection:(MTLAutoreleasedRenderPipelineReflection _Nullable * _Nullable)reflection
                                              error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
                                                options:(MTLPipelineOption)options
                                             reflection:(MTLAutoreleasedRenderPipelineReflection _Nullable * _Nullable)reflection
                                                  error:(NSError * _Nullable * _Nullable)error API_AVAILABLE(macos(13.0));
- (void)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
                                         options:(MTLPipelineOption)options
                               completionHandler:(void (^)(id _Nullable, MTLRenderPipelineReflection * _Nullable, NSError * _Nullable))completionHandler API_AVAILABLE(macos(13.0));
- (nullable id)newDrawableWithIOSurface:(IOSurfaceRef)iosurface
                             descriptor:(id)descriptor
                                  layer:(nullable id)layer;

/*
 * Implemented pure-native Metal Heap, Event, SharedEvent, and Fence selectors.
 */
- (nullable id)newHeapWithDescriptor:(id)descriptor;
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length
                                            options:(MTLResourceOptions)options;
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(id)descriptor;
- (nullable id)newEvent;
- (nullable id)newSharedEvent;
- (nullable id)newFence;

/*
 * Implemented pure-native Metal 3 Fast I/O selectors
 * (kill-switch: GARNET_NATIVE_IO_QUEUE=0).
 */
- (nullable id)newIOFileHandleWithURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newIOFileHandleWithURL:(NSURL *)url
                    compressionMethod:(NSInteger)compressionMethod
                                error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newIOHandleWithURL:(NSURL *)url error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newIOHandleWithURL:(NSURL *)url
                compressionMethod:(NSInteger)compressionMethod
                            error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newIOCommandQueueWithDescriptor:(id)descriptor
                                         error:(NSError * _Nullable * _Nullable)error;

/*
 * Implemented pure-native Metal 3 Binary Archive selectors
 * (WindowServer forces supportsBinaryArchives=NO; kill-switch: GARNET_NATIVE_BINARY_ARCHIVE=0).
 */
- (BOOL)supportsBinaryArchives;
- (nullable id)newBinaryArchiveWithDescriptor:(id)descriptor
                                        error:(NSError * _Nullable * _Nullable)error;

/*
 * Fail-closed unimplemented Metal factory selectors. Each increments
 * unsupportedSelectorCalls telemetry and returns nil (with UNSUPPORTED NSError
 * when an error out-pointer is provided). Never returns fake-success objects.
 */
- (nullable id)newIndirectCommandBufferWithDescriptor:(id)descriptor
                                      maxCommandCount:(NSUInteger)maxCount
                                              options:(NSUInteger)options;
- (nullable id)newAccelerationStructureWithDescriptor:(id)descriptor;
- (nullable id)newLibraryWithSource:(NSString *)source
                            options:(nullable id)options
                              error:(NSError * _Nullable * _Nullable)error;

@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_SHELL_H */
