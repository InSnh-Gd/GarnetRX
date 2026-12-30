/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_device_spi.mm - device identity and capability queries, the
 * completion-handler pipeline factories, default libraries and no-copy textures.
 * Capability answers follow what the native compiler and runners implement.
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#include <algorithm>
#include <cmath>

#include "../garnet_glir_bridge.h"
#include "../garnet_system_profile.h"
#include "gm_native_compute_pure.h"
#include "gm_native_mtl_gfx_state.h"
#include "gm_native_rt_bvh8.h"
#import "gm_native_objc_counters.h"
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_objects.h"
#import "gm_native_objc_shell.h"
#import "gm_native_objc_texture.h"

/* MTLArchitecture has no public initializer; callers only read -name. */
__attribute__((visibility("hidden")))
@interface GarnetNativeArchitecture : NSObject <NSCopying>
@property (nonatomic, readonly, copy) NSString *name;
@end
@implementation GarnetNativeArchitecture
- (NSString *)name { return @"amdgpu_gfx12"; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

@interface GarnetDevice (GarnetNativeSpiDeclarations)
- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmDeviceCore;
- (BOOL)supportsFamily:(MTLGPUFamily)family;
- (nullable id)newLibraryWithURL:(NSURL *)url error:(NSError **)error;
- (nullable id)newBufferWithBytesNoCopy:(void *)pointer
                                 length:(NSUInteger)length
                                options:(MTLResourceOptions)options
                            deallocator:(void (^ _Nullable)(void *, NSUInteger))deallocator;
- (nullable id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count;
- (nullable id)newComputePipelineStateWithFunction:(id)function error:(NSError **)error;
- (nullable id)newComputePipelineStateWithFunction:(id)function
                                           options:(MTLPipelineOption)options
                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                             error:(NSError **)error;
- (nullable id)newComputePipelineStateWithDescriptor:(id)descriptor
                                             options:(MTLPipelineOption)options
                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                               error:(NSError **)error;
- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor error:(NSError **)error;
- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor
                                            options:(MTLPipelineOption)options
                                         reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                              error:(NSError **)error;
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor;
@end

static dispatch_queue_t gm_compile_queue(void) {
    return dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
}

/* First numeric IORegistry property found on the accelerator or above it. */
static uint64_t gm_accelerator_property(CFStringRef key) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                       IOServiceMatching("GarnetAccelerator"));
    if (!service) return 0ull;
    CFTypeRef prop = IORegistryEntrySearchCFProperty(service, kIOServicePlane, key, kCFAllocatorDefault,
                                                     kIORegistryIterateRecursively | kIORegistryIterateParents);
    IOObjectRelease(service);
    uint64_t value = 0ull;
    if (prop && CFGetTypeID(prop) == CFNumberGetTypeID()) {
        CFNumberGetValue((CFNumberRef)prop, kCFNumberSInt64Type, &value);
    } else if (prop && CFGetTypeID(prop) == CFStringGetTypeID()) {
        char text[128] = {};
        if (CFStringGetCString((CFStringRef)prop, text, sizeof(text), kCFStringEncodingUTF8)) {
            value = rdna4sp_pci_location_number(text);
        }
    } else if (prop && CFGetTypeID(prop) == CFDataGetTypeID()) {
        const CFIndex n = std::min<CFIndex>(CFDataGetLength((CFDataRef)prop), sizeof(value));
        CFDataGetBytes((CFDataRef)prop, CFRangeMake(0, n), reinterpret_cast<UInt8 *>(&value));
    }
    if (prop) CFRelease(prop);
    return value;
}

namespace gm::native::mtl {

MemoryLimits device_memory_limits(uint64_t vramBytes) {
    PublishedMemoryCaps caps;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                       IOServiceMatching("GarnetAccelerator"));
    if (service) {
        id prop = CFBridgingRelease(IORegistryEntrySearchCFProperty(
            service, kIOServicePlane, CFSTR("Garnet,MemoryCaps"), kCFAllocatorDefault,
            kIORegistryIterateRecursively | kIORegistryIterateParents));
        IOObjectRelease(service);
        if ([prop isKindOfClass:NSDictionary.class]) {
            auto read = [prop](NSString *key) -> uint64_t {
                id n = [prop objectForKey:key];
                return [n isKindOfClass:NSNumber.class] ? [n unsignedLongLongValue] : 0ull;
            };
            caps = {read(@"version"), read(@"physical"), read(@"pool"), read(@"visible"),
                    read(@"application_budget"), read(@"max_buffer"), read(@"composite_max_buffer")};
        }
    }
    return memory_limits(caps, vramBytes, is_current_process_window_server());
}

} // namespace gm::native::mtl

@implementation GarnetDevice (GarnetNativeSpi)

/* ---- Identity ---- */
- (id)originalObject { return self; }
- (NSString *)vendorName { return @"AMD"; }
- (NSString *)productName { return self.name; }
- (NSString *)familyName { return @""; }
- (MTLDeviceLocation)location { return MTLDeviceLocationSlot; }
- (NSUInteger)locationNumber { return static_cast<NSUInteger>(gm_accelerator_property(CFSTR("pcidebug"))); }
- (uint64_t)maxTransferRate {
    const uint64_t rate = rdna4sp_pcie_rate(gm_accelerator_property(CFSTR("IOPCIExpressLinkCapabilities")));
    return rate ? rate : 32000ull;
}
- (id)architecture {
    static GarnetNativeArchitecture *arch;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ arch = [GarnetNativeArchitecture new]; });
    return arch;
}
- (id)targetDeviceArchitecture {
    Class cls = objc_getClass("MTLTargetDeviceArchitecture");
    if (!cls) return nil;
    id arch = [[cls alloc] init];
    auto set32 = [arch](const char *name, uint32_t value) {
        SEL sel = sel_registerName(name);
        if ([arch respondsToSelector:sel]) ((void (*)(id, SEL, uint32_t))objc_msgSend)(arch, sel, value);
    };
    /* The same private target identity the older backend reports ('GRNT'). */
    set32("setCpuType:", 0x47524E54u);
    set32("setSubType:", 1u);
    struct Version { uint32_t major, minor, patch; };
    if ([arch respondsToSelector:sel_registerName("setVersion:")]) {
        ((void (*)(id, SEL, Version))objc_msgSend)(arch, sel_registerName("setVersion:"), Version{1u, 0u, 0u});
    }
    if ([arch respondsToSelector:sel_registerName("setDriverVersion:")]) {
        ((void (*)(id, SEL, uint64_t))objc_msgSend)(arch, sel_registerName("setDriverVersion:"), 1ull);
    }
    return arch;
}
- (NSUInteger)featureProfile { return 10000u; }
- (int)llvmVersion { return (int)GARNET_GLIR_DEFAULT_LLVM_VER; }
- (NSDictionary *)performanceStatistics {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                       IOServiceMatching("GarnetAccelerator"));
    if (!service) return nil;
    id prop = CFBridgingRelease(IORegistryEntryCreateCFProperty(service, CFSTR("PerformanceStatistics"),
                                                                kCFAllocatorDefault, 0));
    IOObjectRelease(service);
    return [prop isKindOfClass:NSDictionary.class] ? prop : nil;
}

/* The device is initialized when created, so there is nothing left to do lazily. */
- (BOOL)supportLazyInitialization { return NO; }

/* ---- Limits ---- */
- (NSUInteger)maxBufferLength {
    auto core = [self gmDeviceCore];
    return core ? static_cast<NSUInteger>(core->memoryLimits.max_buffer) : 0u;
}
- (uint64_t)dedicatedMemorySize {
    auto core = [self gmDeviceCore];
    return core ? core->memoryLimits.dedicated : 0ull;
}
- (NSUInteger)maxThreadgroupMemoryLength { return GM_NATIVE_GFX12_MAX_LDS_BYTES; }
- (NSUInteger)minConstantBufferAlignmentBytes { return 4u; }
- (float)maxPointSize { return GM_NATIVE_MAX_POINT_SIZE_PX; }
- (uint64_t)singleFPConfig { return 0x3Full; }
- (uint64_t)doubleFPConfig { return 0x3Full; }

/* ---- Features ---- */
- (BOOL)areBarycentricCoordsSupported { return YES; }
- (BOOL)supportsShaderBarycentricCoordinates { return YES; }
- (BOOL)supportsPullModelInterpolation { return YES; }
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsBCTextureCompression { return YES; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return YES; }
- (BOOL)supports32bpcMSAATextures { return YES; }
- (BOOL)supportsUnalignedVertexFetch { return YES; }
- (BOOL)supportsSharedStorageHeapResources { return YES; }
- (BOOL)supportsBlackOrWhiteSamplerBorderColors { return YES; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)areRasterOrderGroupsSupported { return YES; }
- (BOOL)supportsCustomBorderColor { return YES; }
- (BOOL)isCustomBorderColorSupported { return YES; }
- (BOOL)supportsForceSeamsOnCubemaps { return YES; }
- (BOOL)areProgrammableSamplePositionsSupported { return NO; }
- (BOOL)supportsPrimitiveRestartOverride { return YES; }
/* Not implemented by the native compiler or encoders. */
- (BOOL)supportsOpenCLTextureWriteSwizzles { return NO; }

- (BOOL)supportsTextureSampleCount:(NSUInteger)count {
    return count == 1u || count == 2u || count == 4u || count == 8u;
}
- (BOOL)supportsSampleCount:(NSUInteger)count { return [self supportsTextureSampleCount:count]; }

- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet {
    /* macOS_GPUFamily1_v1 (10000) .. macOS_GPUFamily2_v1 (10005). */
    const unsigned long fs = static_cast<unsigned long>(featureSet);
    return fs >= 10000ul && fs <= 10005ul && [self supportsFamily:MTLGPUFamilyMac2];
}
- (BOOL)deviceSupportsFeatureSet:(MTLFeatureSet)featureSet { return [self supportsFeatureSet:featureSet]; }

- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count {
    const float (*src)[2] = gm_native_gfx_default_sample_positions(static_cast<uint32_t>(count));
    if (!positions || !src) return;
    for (NSUInteger i = 0u; i < count; ++i) positions[i] = MTLSamplePositionMake(src[i][0], src[i][1]);
}

/* ---- Timestamps and counters ---- */
- (BOOL)supportsTimestampQueries {
    return gm::native::mtl::query_device_counter_caps([self gmDeviceCore]).supported ? YES : NO;
}
- (uint64_t)queryTimestampFrequency {
    const auto caps = gm::native::mtl::query_device_counter_caps([self gmDeviceCore]);
    return caps.supported && caps.period_ns > 0.0 ? static_cast<uint64_t>(llround(1e9 / caps.period_ns)) : 0ull;
}
- (NSUInteger)sizeOfCounterHeapEntry:(MTL4CounterHeapType)type API_AVAILABLE(macos(26.0)) {
    return type == MTL4CounterHeapTypeTimestamp ? sizeof(MTL4TimestampHeapEntry) : 0u;
}

/* ---- Size queries ---- */
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size {
    const NSUInteger align = gm::native::kNativeRtAsAlignBytes;
    return (MTLSizeAndAlign){ size ? (size + align - 1u) / align * align : 0u, align };
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithDescriptor:(MTLAccelerationStructureDescriptor *)descriptor {
    return [self heapAccelerationStructureSizeAndAlignWithSize:
                     [self accelerationStructureSizesWithDescriptor:descriptor].accelerationStructureSize];
}
- (MTLSizeAndAlign)tensorSizeAndAlignWithDescriptor:(MTLTensorDescriptor *)descriptor API_AVAILABLE(macos(26.0)) {
    MTLTensorExtents *shape = descriptor.dimensions, *strides = descriptor.strides;
    NSUInteger bits = 0u;
    switch (descriptor.dataType) {
        case MTLTensorDataTypeFloat32: case MTLTensorDataTypeInt32: case MTLTensorDataTypeUInt32: bits = 32u; break;
        case MTLTensorDataTypeFloat16: case MTLTensorDataTypeBFloat16:
        case MTLTensorDataTypeInt16: case MTLTensorDataTypeUInt16: bits = 16u; break;
        case MTLTensorDataTypeInt8: case MTLTensorDataTypeUInt8: bits = 8u; break;
        case MTLTensorDataTypeInt4: case MTLTensorDataTypeUInt4: bits = 4u; break;
        default: return (MTLSizeAndAlign){0u, 0u};
    }
    /* 4-bit elements are packed in pairs: an odd row or row stride has no layout. */
    if (bits == 4u && shape.rank &&
        (([shape extentAtDimensionIndex:0] & 1) || (strides.rank > 1 && ([strides extentAtDimensionIndex:1] & 1))))
        return (MTLSizeAndAlign){0u, 0u};
    NSUInteger elements = 1u;
    for (NSUInteger i = 0; i < shape.rank; ++i) {
        const NSUInteger extent = static_cast<NSUInteger>([shape extentAtDimensionIndex:i]);
        const NSUInteger step = strides ? static_cast<NSUInteger>([strides extentAtDimensionIndex:i]) : 0u;
        if (strides) elements = std::max(elements, extent * step);
        else elements *= extent;
    }
    return [self heapBufferSizeAndAlignWithLength:(elements * bits + 7u) / 8u options:descriptor.resourceOptions];
}

/* ---- Queues ---- */
- (id)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)descriptor API_AVAILABLE(macos(15.0)) {
    const NSUInteger count = descriptor.maxCommandBufferCount ?: 64u;
    GarnetNativeCommandQueue *queue = [self newCommandQueueWithMaxCommandBufferCount:count];
    if (queue) queue->_logState = descriptor.logState;
    SEL gl = sel_registerName("isOpenGLQueue");
    if (queue && [descriptor respondsToSelector:gl]) {
        queue->_openGLQueue = ((BOOL (*)(id, SEL))objc_msgSend)(descriptor, gl);
    }
    return queue;
}

/* ---- Completion-handler pipeline factories ---- */
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    dispatch_async(gm_compile_queue(), ^{
        NSError *error = nil;
        id state = [self newComputePipelineStateWithFunction:function error:&error];
        handler(state, error);
    });
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                                    options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    dispatch_async(gm_compile_queue(), ^{
        NSError *error = nil;
        MTLAutoreleasedComputePipelineReflection reflection = nil;
        id state = [self newComputePipelineStateWithFunction:function options:options
                                                  reflection:&reflection error:&error];
        handler(state, reflection, error);
    });
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                      options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    MTLComputePipelineDescriptor *snapshot = [descriptor copy];
    dispatch_async(gm_compile_queue(), ^{
        NSError *error = nil;
        MTLAutoreleasedComputePipelineReflection reflection = nil;
        id state = [self newComputePipelineStateWithDescriptor:snapshot options:options
                                                    reflection:&reflection error:&error];
        handler(state, reflection, error);
    });
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    [self newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone
                              completionHandler:^(id<MTLComputePipelineState> state,
                                                  MTLComputePipelineReflection *, NSError *error) {
        handler(state, error);
    }];
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
    MTLRenderPipelineDescriptor *snapshot = [descriptor copy];
    dispatch_async(gm_compile_queue(), ^{
        NSError *error = nil;
        id state = [self newRenderPipelineStateWithDescriptor:snapshot error:&error];
        handler(state, error);
    });
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
                                     options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    MTLRenderPipelineDescriptor *snapshot = [descriptor copy];
    dispatch_async(gm_compile_queue(), ^{
        NSError *error = nil;
        MTLAutoreleasedRenderPipelineReflection reflection = nil;
        id state = [self newRenderPipelineStateWithDescriptor:snapshot options:options
                                                   reflection:&reflection error:&error];
        handler(state, reflection, error);
    });
}

/* ---- Default libraries ---- */
- (id)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    if (error) *error = nil;
    NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
    if (!url) {
        if (error) {
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFileNotFound
                                     userInfo:@{NSLocalizedDescriptionKey : @"bundle has no default.metallib"}];
        }
        return nil;
    }
    return [self newLibraryWithURL:url error:error];
}
- (id)newDefaultLibrary { return [self newDefaultLibraryWithBundle:NSBundle.mainBundle error:nil]; }

/* ---- No-copy textures: a linear texture over a no-copy buffer ---- */
- (id)gmNoCopyTexture:(void *)pointer
               length:(NSUInteger)length
          deallocator:(void (^)(void *, NSUInteger))deallocator
           descriptor:(MTLTextureDescriptor *)descriptor
               offset:(NSUInteger)offset
          bytesPerRow:(NSUInteger)bytesPerRow {
    if (!descriptor || offset >= length) return nil;
    const MTLResourceOptions options = descriptor.storageMode << MTLResourceStorageModeShift;
    /* The caller keeps ownership of the pages unless a texture is returned. */
    __block BOOL owned = NO;
    id<MTLBuffer> buffer = [self newBufferWithBytesNoCopy:pointer length:length options:options
                                              deallocator:!deallocator ? (void (^)(void *, NSUInteger))nil : ^(void *p, NSUInteger n) {
        if (owned) deallocator(p, n);
    }];
    id texture = [buffer newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
    owned = texture != nil;
    return texture;
}
- (id)newTextureWithBytesNoCopy:(void *)pointer
                         length:(NSUInteger)length
                     descriptor:(MTLTextureDescriptor *)descriptor
                    deallocator:(void (^)(void *, NSUInteger))deallocator {
    const auto *traits = gm::native::mtl::lookup_mtl_format_traits((uint32_t)descriptor.pixelFormat);
    if (!traits) return nil;
    return [self gmNoCopyTexture:pointer length:length deallocator:deallocator descriptor:descriptor
                          offset:0u bytesPerRow:descriptor.width * traits->bpe];
}
- (id)newTiledTextureWithBytesNoCopy:(void *)pointer
                              length:(NSUInteger)length
                          descriptor:(MTLTextureDescriptor *)descriptor
                              offset:(NSUInteger)offset
                         bytesPerRow:(NSUInteger)bytesPerRow {
    return [self newTiledTextureWithBytesNoCopy:pointer length:length deallocator:nil descriptor:descriptor
                                         offset:offset bytesPerRow:bytesPerRow];
}
- (id)newTiledTextureWithBytesNoCopy:(void *)pointer
                              length:(NSUInteger)length
                         deallocator:(void (^)(void *, NSUInteger))deallocator
                          descriptor:(MTLTextureDescriptor *)descriptor
                              offset:(NSUInteger)offset
                         bytesPerRow:(NSUInteger)bytesPerRow {
    id texture = [self gmNoCopyTexture:pointer length:length deallocator:deallocator descriptor:descriptor
                                offset:offset bytesPerRow:bytesPerRow];
    [(GarnetNativeTexture *)texture gmExpectParentChangeNotices];
    return texture;
}

@end
