/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_device_extra.mm - smaller device, heap, pipeline and dynamic
 * library entry points that Metal.framework and tools call.
 */
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>

#include <algorithm>

#include "gm_native_mtl_gfx_state.h"
#import "gm_native_objc_log.h"
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_dynlib.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_icb.h"
#import "gm_native_objc_mesh.h"
#import "gm_native_objc_reflection.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_texture.h"
#include "gm_native_xr10_pure.h"

using gm::native::mtl::ArgumentLayout;

/* What newIndirectArgumentBufferLayoutWithStructType: returns; only its encoders use it. */
__attribute__((visibility("hidden")))
@interface GarnetNativeArgumentBufferLayout : NSObject {
@public
    std::shared_ptr<const ArgumentLayout> layout;
}
@end
@implementation GarnetNativeArgumentBufferLayout
- (BOOL)bufferLayoutMatchesFrontEndLayout { return YES; }
@end

@implementation GarnetDevice (Extra)

- (id)newIndirectArgumentBufferLayoutWithStructType:(MTLStructType *)type {
    if (![type isKindOfClass:MTLStructType.class]) return nil;
    GarnetNativeArgumentBufferLayout *out = [GarnetNativeArgumentBufferLayout new];
    out->layout = ArgumentLayout::from_struct(type);
    return out->layout ? out : nil;
}
- (id)newArgumentEncoderWithLayout:(id)layout {
    if (![layout isKindOfClass:GarnetNativeArgumentBufferLayout.class]) return nil;
    return [[GarnetNativeArgumentEncoder alloc]
        initWithLayout:static_cast<GarnetNativeArgumentBufferLayout *>(layout)->layout
                device:self];
}
- (id)newIndirectArgumentEncoderWithLayout:(id)layout { return [self newArgumentEncoderWithLayout:layout]; }

/* IOSurface properties for -newSharedTextureWithDescriptor:; +1 by the copy naming rule.
 * Metal only shares single-level 2D color textures this way. */
- (NSMutableDictionary *)copyIOSurfaceSharedTextureProperties:(MTLTextureDescriptor *)desc {
    if (!desc || desc.textureType != MTLTextureType2D || desc.depth != 1u || desc.mipmapLevelCount != 1u ||
        desc.arrayLength != 1u || desc.sampleCount != 1u || !desc.width || !desc.height ||
        desc.width > 16384u || desc.height > 16384u)
        return nil;
    const auto *traits = gm::native::mtl::lookup_mtl_format_traits((uint32_t)desc.pixelFormat);
    if (!traits || !traits->bpe || traits->is_compressed || traits->is_depth || traits->is_stencil) return nil;
    const uint32_t fmtRaw = (uint32_t)desc.pixelFormat;
    const uint32_t apiBpe = gm::native::xr10::is_xr10_mtl_format(fmtRaw)
                                ? gm::native::xr10::xr10_logical_bpe(fmtRaw)
                                : traits->bpe;
    const NSUInteger align = std::max<NSUInteger>(
        [(id<MTLDevice>)self minimumLinearTextureAlignmentForPixelFormat:desc.pixelFormat], 1u);
    const NSUInteger bytesPerRow = (desc.width * apiBpe + align - 1u) / align * align;
    NSMutableDictionary *properties = [NSMutableDictionary dictionaryWithDictionary:@{
        (__bridge NSString *)kIOSurfaceWidth : @(desc.width),
        (__bridge NSString *)kIOSurfaceHeight : @(desc.height),
        (__bridge NSString *)kIOSurfaceBytesPerElement : @((NSUInteger)apiBpe),
        (__bridge NSString *)kIOSurfaceBytesPerRow : @(bytesPerRow),
        (__bridge NSString *)kIOSurfaceAllocSize : @((bytesPerRow * desc.height + 4095u) & ~4095ul),
    }];
    const uint32_t fourcc = gm_iosurface_fourcc_for_format((uint32_t)desc.pixelFormat);
    if (fourcc) properties[(__bridge NSString *)kIOSurfacePixelFormat] = @(fourcc);
    return properties;
}

- (id)newLogStateWithDescriptor:(MTLLogStateDescriptor *)descriptor error:(NSError **)error API_AVAILABLE(macos(15.0)) {
    if ([descriptor isKindOfClass:MTLLogStateDescriptor.class])
        return [[GarnetNativeLogState alloc] initWithDevice:self bufferSize:descriptor.bufferSize
                                                      level:descriptor.level error:error];
    if (error)
        *error = [NSError errorWithDomain:MTLLogStateErrorDomain code:MTLLogStateErrorInvalid
                                 userInfo:@{NSLocalizedDescriptionKey : @"a log state needs a descriptor"}];
    return nil;
}

- (id)newBufferWithLength:(NSUInteger)length
                  options:(MTLResourceOptions)options
  placementSparsePageSize:(NSInteger)pageSize {
    return [[GarnetNativeBuffer alloc] initSparseWithCore:[self gmDeviceCore] device:self length:length
                                                  options:options pageSize:pageSize];
}

@end

@implementation GarnetNativeHeap (SizeQueries)
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)descriptor {
    return [(id<MTLDevice>)self.device heapTextureSizeAndAlignWithDescriptor:descriptor];
}
@end

/* Compiling against a dynamic library reads its AIR through -airData. */
@implementation GarnetNativeDynamicLibrary (CompilerSpi)
- (dispatch_data_t)airData NS_RETURNS_RETAINED {
    for (const auto &module : [self gmContainer].modules) {
        if ((module.kind == gm::native::dynlib::kPayloadMetallib ||
             module.kind == gm::native::dynlib::kPayloadAirBitcode) && !module.data.empty())
            return dispatch_data_create(module.data.data(), module.data.size(), nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    }
    return nil;
}
/* Libraries are held in memory; there is no on-disk original to name. */
- (NSString *)libraryPath { return nil; }
@end

@implementation GarnetNativeComputePipelineState (Extra)
- (void)setLabel:(NSString *)label { [self setValue:[label copy] forKey:@"label"]; }
/* The value -setComputePipelineState: stores for shaders that encode indirect commands. */
- (MTLResourceID)gpuResourceID { return (MTLResourceID){._impl = [self gmEnsureIcbMirrorGpuVA]}; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dimensions {
    const auto &bindings = [self gmBindings];
    return bindings ? bindings->imageblock_stride * dimensions.width * dimensions.height : 0u;
}
@end

@implementation GarnetNativeRenderPipelineState (Extra)
- (void)setLabel:(NSString *)label { [self setValue:[label copy] forKey:@"label"]; }
@end
@implementation GarnetNativeMeshRenderPipelineState (Extra)
- (void)setLabel:(NSString *)label { [self setValue:[label copy] forKey:@"label"]; }
@end
