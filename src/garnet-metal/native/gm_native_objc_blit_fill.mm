// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

/* Blit encoder fills of textures and of buffers with 32 bit patterns, and tensor copies.
 * Fills are copies from a staging buffer, so they work on every surface a copy reaches. */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_texture.h"

#include "garnet_tensor_pure.h"
#include "gm_native_surface.h"
#include "util/format/u_format.h"

#include <algorithm>
#include <cstring>

using gm::native::mtl::make_native_objc_error;

/* MTLTensorExtents without requiring the macOS 26 SDK type. */
@protocol GmTensorExtents <NSObject>
- (NSUInteger)rank;
- (NSInteger)extentAtDimensionIndex:(NSUInteger)index;
@end

namespace {

constexpr NSUInteger kPatternChunk = 1u << 20;

void reject(GarnetNativeCommandBuffer *cb, NSString *why) {
    [cb gmRecordEncodeError:make_native_objc_error(5, why)];
}

/* A shared buffer that repeats `pattern` over `length` bytes. */
id<MTLBuffer> pattern_buffer(GarnetNativeCommandBuffer *cb, const void *pattern, NSUInteger size,
                             NSUInteger length) {
    id<MTLBuffer> buffer = [((id<MTLCommandBuffer>)cb).device newBufferWithLength:length
                                                                  options:MTLResourceStorageModeShared];
    if (!buffer) {
        [cb gmRecordEncodeError:make_native_objc_error(4, @"cannot allocate the fill staging buffer")];
        return nil;
    }
    auto *bytes = static_cast<uint8_t *>(buffer.contents);
    for (NSUInteger done = 0; done < length; done += size)
        std::memcpy(bytes + done, pattern, std::min(size, length - done));
    return buffer;
}

const gm::native::PixelFormatInfo *format_info(MTLPixelFormat format) {
    return gm::native::lookup_pixel_format(static_cast<gm::native::PixelFormat>(static_cast<uint32_t>(format)));
}

NSUInteger slice_count(id<MTLTexture> tex) {
    const BOOL cube = tex.textureType == MTLTextureTypeCube || tex.textureType == MTLTextureTypeCubeArray;
    return std::max<NSUInteger>(tex.arrayLength, 1) * (cube ? 6 : 1);
}

/* One texel (or block) of `format` holding `color`. */
bool encode_color(MTLPixelFormat format, MTLClearColor color, uint8_t out[16], NSUInteger &size) {
    const auto *info = format_info(format);
    if (!info || info->is_compressed || info->is_depth || info->is_stencil) return false;
    const auto pipe = static_cast<enum pipe_format>(info->pipe_format);
    const double in[4] = {color.red, color.green, color.blue, color.alpha};
    std::memset(out, 0, 16);
    size = info->bpe;
    if (util_format_is_pure_uint(pipe)) {
        uint32_t v[4];
        for (int i = 0; i < 4; ++i) v[i] = static_cast<uint32_t>(std::max(0.0, std::min(in[i], 4294967295.0)));
        util_format_pack_rgba(pipe, out, v, 1);
    } else if (util_format_is_pure_sint(pipe)) {
        int32_t v[4];
        for (int i = 0; i < 4; ++i)
            v[i] = static_cast<int32_t>(std::max(-2147483648.0, std::min(in[i], 2147483647.0)));
        util_format_pack_rgba(pipe, out, v, 1);
    } else {
        float v[4];
        for (int i = 0; i < 4; ++i) v[i] = static_cast<float>(in[i]);
        util_format_pack_rgba(pipe, out, v, 1);
    }
    return true;
}

/* Fills a region with one repeated texel: every depth slice copies the same staging image. */
void fill_texture(GarnetNativeBlitCommandEncoder *encoder, id object, NSUInteger level, NSUInteger slice,
                  MTLRegion region, const void *texel, NSUInteger size) {
    GarnetNativeCommandBuffer *cb = [encoder gmLiveCommandBuffer];
    if (!cb) return;
    if (![object isKindOfClass:GarnetNativeTexture.class] || !texel)
        return reject(cb, @"fillTexture requires a texture and a texel value");
    id<MTLTexture> tex = object;
    const auto *info = format_info(tex.pixelFormat);
    if (tex.device != ((id<MTLCommandBuffer>)cb).device || tex.sampleCount > 1 || !info ||
        (info->is_depth && info->is_stencil))
        return reject(cb, @"fillTexture needs a single-sample texture of one plane on this device");
    if (size != info->bpe) return reject(cb, @"fillTexture value must be exactly one texel or block");
    if (level >= tex.mipmapLevelCount || slice >= slice_count(tex))
        return reject(cb, @"fillTexture level or slice out of range");
    const NSUInteger width = std::max<NSUInteger>(tex.width >> level, 1);
    const NSUInteger height = std::max<NSUInteger>(tex.height >> level, 1);
    const NSUInteger depth = std::max<NSUInteger>(tex.depth >> level, 1);
    const auto inside = [](NSUInteger origin, NSUInteger count, NSUInteger limit) {
        return origin <= limit && count <= limit - origin;
    };
    const auto aligned = [](NSUInteger origin, NSUInteger count, NSUInteger limit, NSUInteger block) {
        return origin % block == 0 && (count % block == 0 || origin + count == limit);
    };
    if (!inside(region.origin.x, region.size.width, width) || !inside(region.origin.y, region.size.height, height) ||
        !inside(region.origin.z, region.size.depth, depth) ||
        !aligned(region.origin.x, region.size.width, width, info->blk_w) ||
        !aligned(region.origin.y, region.size.height, height, info->blk_h))
        return reject(cb, @"fillTexture region out of range or not on block boundaries");
    if (!region.size.width || !region.size.height || !region.size.depth) return;

    const NSUInteger row = (region.size.width + info->blk_w - 1) / info->blk_w * size;
    const NSUInteger image = (region.size.height + info->blk_h - 1) / info->blk_h * row;
    id<MTLBuffer> staging = pattern_buffer(cb, texel, size, image);
    if (!staging) return;
    MTLOrigin origin = region.origin;
    for (NSUInteger z = 0; z < region.size.depth; ++z, ++origin.z)
        [(id<MTLBlitCommandEncoder>)encoder copyFromBuffer:staging sourceOffset:0 sourceBytesPerRow:row
            sourceBytesPerImage:image sourceSize:MTLSizeMake(region.size.width, region.size.height, 1)
            toTexture:tex destinationSlice:slice destinationLevel:level destinationOrigin:origin];
}

struct TensorSlice {
    rdna4_tensor_layout layout{};
    int64_t shape[RDNA4_TENSOR_MAX_RANK]{};
    int64_t origin[RDNA4_TENSOR_MAX_RANK]{};
    int64_t extent[RDNA4_TENSOR_MAX_RANK]{};
};

/* Metal slices list the fastest axis first, opposite the native descriptor. */
bool unpack_tensor(id object, id<GmTensorExtents> origin, id<GmTensorExtents> dimensions, id<MTLDevice> device,
                   TensorSlice &out) {
    if (![object isKindOfClass:GarnetNativeTensor.class]) return false;
    auto *tensor = static_cast<GarnetNativeTensor *>(object);
    const auto &desc = [tensor gmTensorDescriptor];
    if (!tensor.gmBacking || (id)tensor.gmBacking.device != (id)device ||
        ![origin respondsToSelector:@selector(extentAtDimensionIndex:)] ||
        ![dimensions respondsToSelector:@selector(extentAtDimensionIndex:)] ||
        origin.rank != desc.rank || dimensions.rank != desc.rank)
        return false;
    out.layout.element_bits = desc.element_bytes ? desc.element_bytes * 8u : 4u;
    out.layout.alignment = rdna4_tensor_min_alignment(out.layout.element_bits);
    for (uint32_t i = 0; i < desc.rank; ++i) {
        out.layout.byte_strides[i] = desc.byte_strides[desc.rank - 1 - i];
        out.shape[i] = desc.extents[desc.rank - 1 - i];
        out.origin[i] = [origin extentAtDimensionIndex:i];
        out.extent[i] = [dimensions extentAtDimensionIndex:i];
    }
    return true;
}

} // namespace

@implementation GarnetNativeBlitCommandEncoder (GarnetNativeFill)

- (void)fillBuffer:(id)buffer range:(NSRange)range pattern4:(uint32_t)pattern {
    GarnetNativeCommandBuffer *cb = [self gmLiveCommandBuffer];
    if (!cb) return;
    if (![buffer isKindOfClass:GarnetNativeBuffer.class] || [(id<MTLBuffer>)buffer device] != ((id<MTLCommandBuffer>)cb).device ||
        range.location > [(id<MTLBuffer>)buffer length] ||
        range.length > [(id<MTLBuffer>)buffer length] - range.location || (range.location | range.length) % 4)
        return reject(cb, @"fillBuffer pattern4 needs a buffer and a 4 byte aligned range inside it");
    if (pattern == (pattern & 0xffu) * 0x01010101u) {
        [(id<MTLBlitCommandEncoder>)self fillBuffer:buffer range:range value:static_cast<uint8_t>(pattern)];
        return;
    }
    if (!range.length) return;
    const NSUInteger chunk = std::min(range.length, kPatternChunk);
    id<MTLBuffer> staging = pattern_buffer(cb, &pattern, sizeof(pattern), chunk);
    if (!staging) return;
    for (NSUInteger done = 0; done < range.length; done += chunk)
        [(id<MTLBlitCommandEncoder>)self copyFromBuffer:staging sourceOffset:0 toBuffer:buffer
            destinationOffset:range.location + done size:std::min(chunk, range.length - done)];
}

- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              bytes:(const void *)bytes length:(NSUInteger)length {
    fill_texture(self, texture, level, slice, region, bytes, length);
}

- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              color:(MTLClearColor)color pixelFormat:(MTLPixelFormat)format {
    GarnetNativeCommandBuffer *cb = [self gmLiveCommandBuffer];
    if (!cb) return;
    uint8_t texel[16];
    NSUInteger size = 0;
    if (!encode_color(format, color, texel, size))
        return reject(cb, @"fillTexture color needs an uncompressed color pixel format");
    fill_texture(self, texture, level, slice, region, texel, size);
}

- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              color:(MTLClearColor)color {
    GarnetNativeCommandBuffer *cb = [self gmLiveCommandBuffer];
    if (!cb) return;
    if (![texture isKindOfClass:GarnetNativeTexture.class]) return reject(cb, @"fillTexture requires a texture");
    [self fillTexture:texture level:level slice:slice region:region color:color
          pixelFormat:[(id<MTLTexture>)texture pixelFormat]];
}

- (void)copyFromTensor:(id)sourceTensor
          sourceOrigin:(id)sourceOrigin
      sourceDimensions:(id)sourceDimensions
              toTensor:(id)destinationTensor
     destinationOrigin:(id)destinationOrigin
 destinationDimensions:(id)destinationDimensions {
    GarnetNativeCommandBuffer *cb = [self gmLiveCommandBuffer];
    if (!cb) return;
    TensorSlice src, dst;
    auto *a = static_cast<GarnetNativeTensor *>(sourceTensor);
    auto *b = static_cast<GarnetNativeTensor *>(destinationTensor);
    if (!unpack_tensor(a, sourceOrigin, sourceDimensions, ((id<MTLCommandBuffer>)cb).device, src) ||
        !unpack_tensor(b, destinationOrigin, destinationDimensions, ((id<MTLCommandBuffer>)cb).device, dst) ||
        a.rank != b.rank || a.dataType != b.dataType)
        return reject(cb, @"invalid tensor copy operands");
    struct Copy {
        id<MTLBlitCommandEncoder> encoder;
        GarnetNativeBuffer *src;
        GarnetNativeBuffer *dst;
    } copy{(id<MTLBlitCommandEncoder>)self, a.gmBacking, b.gmBacking};
    auto emit = [](uint64_t from, uint64_t to, uint64_t bytes, void *ctx) {
        auto &c = *static_cast<Copy *>(ctx);
        [c.encoder copyFromBuffer:(id<MTLBuffer>)c.src sourceOffset:from - c.src.gmBaseGpuVA
                         toBuffer:(id<MTLBuffer>)c.dst destinationOffset:to - c.dst.gmBaseGpuVA size:bytes];
        return true;
    };
    /* Absolute addresses catch aliases between distinct views of a placement heap. */
    if (!rdna4_tensor_copy_plan_bits(a.rank, src.layout.element_bits, dst.layout.element_bits,
                                     src.shape, &src.layout, a.gpuAddress, src.origin, src.extent,
                                     dst.shape, &dst.layout, b.gpuAddress, dst.origin, dst.extent,
                                     true, emit, &copy))
        reject(cb, @"invalid, out-of-bounds or overlapping tensor copy");
}

- (void)copyFromTensor:(id)sourceTensor
           sourceSlice:(GmTensorSlice)sourceSlice
              toTensor:(id)destinationTensor
      destinationSlice:(GmTensorSlice)destinationSlice {
    [self copyFromTensor:sourceTensor sourceOrigin:sourceSlice.origin sourceDimensions:sourceSlice.dimensions
                toTensor:destinationTensor destinationOrigin:destinationSlice.origin
   destinationDimensions:destinationSlice.dimensions];
}

@end
