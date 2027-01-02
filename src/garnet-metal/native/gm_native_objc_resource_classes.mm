/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_resource_classes.mm - per-class MTLResource-family properties
 * (buffer, texture, sparse texture, tensor, heap, sampler, depth-stencil).
 */
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <algorithm>
#include <cstring>

#include "gm_native_mem.h"
#include "gm_native_mtl_gfx_state.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_objects.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_texture.h"

namespace {

NSUInteger gm_texel_bytes(MTLPixelFormat format) {
    const auto *traits = gm::native::mtl::lookup_mtl_format_traits(static_cast<uint32_t>(format));
    return traits ? static_cast<NSUInteger>(traits->bpe) : 0u;
}

bool gm_is_bc_format(MTLPixelFormat format) {
    return format >= MTLPixelFormatBC1_RGBA && format <= MTLPixelFormatBC7_RGBAUnorm_sRGB;
}

NSUInteger gm_face_count(MTLTextureType type) {
    return (type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray) ? 6u : 1u;
}

uint32_t gm_swizzle_key(MTLTextureSwizzleChannels s) {
    return static_cast<uint32_t>(s.red) | (static_cast<uint32_t>(s.green) << 8) |
           (static_cast<uint32_t>(s.blue) << 16) | (static_cast<uint32_t>(s.alpha) << 24);
}

} // namespace

@interface NSObject (GarnetNativeViewFactory)
- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)format
                        textureType:(MTLTextureType)type
                             levels:(NSRange)levels
                             slices:(NSRange)slices
                            swizzle:(MTLTextureSwizzleChannels)swizzle;
@end

/* -------------------------------------------------------------------------
 * Buffer
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeBuffer (ResourceProperties)

/* Debug markers name ranges for capture tools; there is no GPU-visible effect. */
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers {}
- (IOSurfaceRef)iosurface { return NULL; }
- (void *)virtualAddress { return [(id<MTLBuffer>)self contents]; }

- (id)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                              offset:(NSUInteger)offset
                         bytesPerRow:(NSUInteger)bytesPerRow
                       bytesPerImage:(NSUInteger)bytesPerImage {
    (void)bytesPerImage;
    return [(id<MTLBuffer>)self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}

- (id)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
                             offset:(NSUInteger)offset
                        bytesPerRow:(NSUInteger)bytesPerRow {
    return [(id<MTLBuffer>)self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}

@end

/* -------------------------------------------------------------------------
 * Texture
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeTexture (ResourceProperties)

- (NSUInteger)bytesPerPixel { return gm_texel_bytes(self.pixelFormat); }
- (BOOL)isCompressed { return gm_is_bc_format(self.pixelFormat); }
- (BOOL)isDrawable {
    id anchor = [self gmIoAccelAnchor];
    if (anchor) {
        SEL sel = sel_registerName("isDrawable");
        if ([anchor respondsToSelector:sel]) {
            typedef BOOL (*Fn)(id, SEL);
            return ((Fn)objc_msgSend)(anchor, sel);
        }
    }
    return NO;
}
- (BOOL)isShareable { return self.iosurface != NULL; }
- (BOOL)allowGPUOptimizedContents { return YES; }
/* Would announce -generateMipmapLevel:slice:, which no backend has; callers use a blit encoder instead. */
- (BOOL)canGenerateMipmapLevels { return NO; }
- (NSUInteger)numFaces { return gm_face_count(self.textureType); }
- (uint32_t)swizzleKey { return gm_swizzle_key(self.swizzle); }
- (void *)resourceRef {
    id anchor = [self gmIoAccelAnchor];
    if (anchor) {
        SEL sel = sel_registerName("resourceRef");
        if ([anchor respondsToSelector:sel]) {
            typedef void *(*Fn)(id, SEL);
            return ((Fn)objc_msgSend)(anchor, sel);
        }
    }
    return NULL;
}
- (unsigned int)resourceID {
    const unsigned int rid = [self gmIoAccelResourceID];
    if (rid != 0u) return rid;
    id anchor = [self gmIoAccelAnchor];
    if (anchor) {
        SEL sel = sel_registerName("resourceID");
        if ([anchor respondsToSelector:sel]) {
            typedef unsigned int (*Fn)(id, SEL);
            return ((Fn)objc_msgSend)(anchor, sel);
        }
    }
    return 0u;
}
- (NSUInteger)resourceIndex {
    id anchor = [self gmIoAccelAnchor];
    if (anchor) {
        SEL sel = sel_registerName("resourceIndex");
        if ([anchor respondsToSelector:sel]) {
            typedef NSUInteger (*Fn)(id, SEL);
            return ((Fn)objc_msgSend)(anchor, sel);
        }
    }
    return 0u;
}
- (uint64_t)gpuAddress { return [self gmBaseGpuVA]; }
- (id)remoteStorageTexture { return nil; }
- (id)newRemoteTextureViewForDevice:(id)device { (void)device; return nil; }

- (id<MTLResource>)rootResource {
    if (self.parentTexture) return [(id<MTLTexture>)self.parentTexture rootResource];
    return (id<MTLResource>)(self.buffer ?: self);
}

/* The host pointer behind a buffer-backed or IOSurface-backed texture, else NULL. */
- (void *)virtualAddress {
    if (self.buffer) {
        uint8_t *base = static_cast<uint8_t *>([(id<MTLBuffer>)self.buffer contents]);
        return base ? base + self.bufferOffset : NULL;
    }
    IOSurfaceRef surface = self.iosurface;
    if (!surface) return NULL;
    return IOSurfaceGetPlaneCount(surface) > 0
               ? IOSurfaceGetBaseAddressOfPlane(surface, self.iosurfacePlane)
               : IOSurfaceGetBaseAddress(surface);
}

/* The CPU wrote the backing store directly; drain write-combined stores before GPU reads. */
- (void)didModifyData {
    gm::native::flush_write_combined_store_fence();
    [self gmNoteParentChanged];
}

- (id)newTextureViewWithDescriptor:(id)descriptor API_AVAILABLE(macos(26.0)) {
    MTLTextureViewDescriptor *d = static_cast<MTLTextureViewDescriptor *>(descriptor);
    if (![d isKindOfClass:MTLTextureViewDescriptor.class]) return nil;
    return [(NSObject *)self newTextureViewWithPixelFormat:d.pixelFormat
                                              textureType:d.textureType
                                                   levels:d.levelRange
                                                   slices:d.sliceRange
                                                  swizzle:d.swizzle];
}

@end

/* -------------------------------------------------------------------------
 * Tensor: a shaped view of a buffer range.
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeTensor (ResourceProperties)

- (GarnetDevice *)device { return self.gmBacking.device; }
- (MTLStorageMode)storageMode { return [(id<MTLBuffer>)self.gmBacking storageMode]; }
- (MTLCPUCacheMode)cpuCacheMode { return [(id<MTLBuffer>)self.gmBacking cpuCacheMode]; }
- (MTLHazardTrackingMode)hazardTrackingMode { return [(id<MTLBuffer>)self.gmBacking hazardTrackingMode]; }
- (id)heap { return [(id<MTLBuffer>)self.gmBacking heap]; }
- (NSUInteger)heapOffset { return [(id<MTLBuffer>)self.gmBacking heapOffset] + self.offset; }
- (NSUInteger)bufferOffset { return self.offset; }

- (NSUInteger)allocatedSize {
    const auto &d = [self gmTensorDescriptor];
    uint64_t bytes = d.element_bytes;
    /* Highest addressed byte: the outermost dimension times its stride (packed types too). */
    for (uint32_t i = 0; i < d.rank; ++i) bytes = std::max(bytes, d.extents[i] * d.byte_strides[i]);
    return static_cast<NSUInteger>(bytes);
}

- (MTLTensorExtents *)gmExtentsFrom:(BOOL)strides API_AVAILABLE(macos(26.0)) {
    NSInteger values[MTL_TENSOR_MAX_RANK] = {};
    const NSUInteger rank = self.rank;
    for (NSUInteger i = 0; i < rank && i < MTL_TENSOR_MAX_RANK; ++i) {
        values[i] = static_cast<NSInteger>(strides ? [self gmStrideElementsAtDimension:i]
                                                   : [self gmExtentAtDimension:i]);
    }
    return [[MTLTensorExtents alloc] initWithRank:rank values:rank ? values : NULL];
}
- (MTLTensorExtents *)dimensions API_AVAILABLE(macos(26.0)) { return [self gmExtentsFrom:NO]; }
- (MTLTensorExtents *)strides API_AVAILABLE(macos(26.0)) { return [self gmExtentsFrom:YES]; }

/* Host strides are in elements, dimension 0 innermost, like the tensor's own. */
- (void)gmCopySlice:(MTLTensorExtents *)origin
             extent:(MTLTensorExtents *)extent
               host:(uint8_t *)host
            strides:(MTLTensorExtents *)strides
             upload:(BOOL)upload API_AVAILABLE(macos(26.0)) {
    const NSUInteger rank = self.rank;
    const NSUInteger element = [self gmTensorDescriptor].element_bytes;
    uint8_t *base = static_cast<uint8_t *>([(id<MTLBuffer>)self.gmBacking contents]);
    const bool nibbles = element == 0u; /* 4-bit elements, two to a byte */
    bool ok = host && base && origin && extent && strides &&
              origin.rank == rank && extent.rank == rank && strides.rank == rank;
    NSUInteger shape[MTL_TENSOR_MAX_RANK] = {}, total = 1u;
    for (NSUInteger i = 0; ok && i < rank; ++i) {
        const NSInteger start = [origin extentAtDimensionIndex:i];
        const NSInteger count = [extent extentAtDimensionIndex:i];
        ok = start >= 0 && count >= 0 && [strides extentAtDimensionIndex:i] >= 0 &&
             static_cast<NSUInteger>(start + count) <= [self gmExtentAtDimension:i];
        shape[i] = static_cast<NSUInteger>(count);
        total *= shape[i];
    }
    /* A 4-bit slice starts and ends on a byte of every row. */
    ok = ok && (!nibbles || (rank && !([origin extentAtDimensionIndex:0] & 1) &&
                             !([extent extentAtDimensionIndex:0] & 1)));
    if (!ok) {
        [NSException raise:NSInvalidArgumentException
                    format:@"tensor slice needs CPU storage, byte-aligned rows and in-range extents"];
    }
    base += self.offset;
    NSUInteger index[MTL_TENSOR_MAX_RANK] = {};
    for (NSUInteger n = 0; n < total; ++n) {
        NSUInteger tensorElement = 0u, hostElement = 0u;
        for (NSUInteger i = 0; i < rank; ++i) {
            tensorElement += (static_cast<NSUInteger>([origin extentAtDimensionIndex:i]) + index[i]) *
                             [self gmStrideElementsAtDimension:i];
            hostElement += index[i] * static_cast<NSUInteger>([strides extentAtDimensionIndex:i]);
        }
        if (nibbles) {
            uint8_t *t = base + tensorElement / 2u, *h = host + hostElement / 2u;
            const unsigned ts = (tensorElement & 1u) * 4u, hs = (hostElement & 1u) * 4u;
            uint8_t *to = upload ? t : h;
            const unsigned value = ((upload ? *h : *t) >> (upload ? hs : ts)) & 0xFu;
            const unsigned shift = upload ? ts : hs;
            *to = static_cast<uint8_t>((*to & ~(0xFu << shift)) | (value << shift));
        } else {
            uint8_t *t = base + tensorElement * element, *h = host + hostElement * element;
            std::memcpy(upload ? t : h, upload ? h : t, element);
        }
        for (NSUInteger i = 0; i < rank && ++index[i] == shape[i]; ++i) index[i] = 0u;
    }
}

- (void)replaceSliceOrigin:(MTLTensorExtents *)origin
           sliceDimensions:(MTLTensorExtents *)extent
                 withBytes:(const void *)bytes
                   strides:(MTLTensorExtents *)strides API_AVAILABLE(macos(26.0)) {
    [self gmCopySlice:origin extent:extent host:(uint8_t *)bytes strides:strides upload:YES];
    gm::native::flush_write_combined_store_fence();
}

- (void)getBytes:(void *)bytes
         strides:(MTLTensorExtents *)strides
 fromSliceOrigin:(MTLTensorExtents *)origin
 sliceDimensions:(MTLTensorExtents *)extent API_AVAILABLE(macos(26.0)) {
    [self gmCopySlice:origin extent:extent host:static_cast<uint8_t *>(bytes) strides:strides upload:NO];
}

@end

/* -------------------------------------------------------------------------
 * Heap, sampler, depth-stencil
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeHeap (ResourceProperties)

- (NSUInteger)allocatedSize { return self.size; }
- (uint64_t)gpuAddress { return [self gmBackingBO].gpu_va; }
- (uint64_t)memoryPoolId { return 0ull; }
- (NSString *)formattedDescription:(NSUInteger)indent {
    (void)indent;
    return [NSString stringWithFormat:@"<%@: %p> size %lu used %lu storage %lu label %@",
            NSStringFromClass(self.class), (__bridge void *)self, (unsigned long)self.size,
            (unsigned long)self.usedSize, (unsigned long)self.storageMode, self.label];
}
- (id)newBufferWithLength:(NSUInteger)length
                  options:(MTLResourceOptions)options
                 atOffset:(NSUInteger)offset {
    return [self newBufferWithLength:length options:options offset:offset];
}
- (id)newTextureWithDescriptor:(id)descriptor atOffset:(NSUInteger)offset {
    return [self newTextureWithDescriptor:descriptor offset:offset];
}
- (id)newAccelerationStructureWithSize:(NSUInteger)size atOffset:(NSUInteger)offset {
    return [(id<MTLHeap>)self newAccelerationStructureWithSize:size offset:offset];
}
- (id)newAccelerationStructureWithDescriptor:(id)descriptor atOffset:(NSUInteger)offset {
    return [(id<MTLHeap>)self newAccelerationStructureWithDescriptor:descriptor offset:offset];
}

@end

@implementation GarnetNativeSamplerState (ResourceProperties)
- (void)setLabel:(NSString *)label { [self setValue:[label copy] forKey:@"label"]; }
@end

@implementation GarnetNativeDepthStencilState (ResourceProperties)

- (void)setLabel:(NSString *)label { [self setValue:[label copy] forKey:@"label"]; }

- (BOOL)readsDepth {
    const auto &s = [self gmState];
    return s.depth_test_enable && s.depth_compare_func != GM_NATIVE_CMP_ALWAYS &&
           s.depth_compare_func != GM_NATIVE_CMP_NEVER;
}
- (BOOL)writesDepth { return [self gmState].depth_write_enable; }

- (BOOL)readsStencil {
    const auto &s = [self gmState];
    auto reads = [](const gm_native_gfx_stencil_face_t &f) {
        auto existing = [](gm_native_stencil_op_t op) {
            return op != GM_NATIVE_STENCIL_KEEP && op != GM_NATIVE_STENCIL_ZERO &&
                   op != GM_NATIVE_STENCIL_REPLACE;
        };
        const bool compares = f.compare_func != GM_NATIVE_CMP_ALWAYS &&
                              f.compare_func != GM_NATIVE_CMP_NEVER && f.read_mask != 0u;
        return compares || (f.write_mask != 0u && (existing(f.fail_op) || existing(f.pass_op) ||
                                                   existing(f.depth_fail_op)));
    };
    return s.stencil_enable && (reads(s.front_stencil) || reads(s.back_stencil));
}

- (BOOL)writesStencil {
    const auto &s = [self gmState];
    auto writes = [](const gm_native_gfx_stencil_face_t &f) {
        return f.write_mask != 0u && (f.fail_op != GM_NATIVE_STENCIL_KEEP ||
                                      f.pass_op != GM_NATIVE_STENCIL_KEEP ||
                                      f.depth_fail_op != GM_NATIVE_STENCIL_KEEP);
    };
    return s.stencil_enable && (writes(s.front_stencil) || writes(s.back_stencil));
}

@end
