/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_blit_spi.mm - mipmap generation, whole-surface texture copies,
 * counter resolves and indirect command buffer blits.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

#include "gm_native_blit_pure.h"
#include "gm_native_icb.h"
#include "gm_native_mtl_gfx_state.h"
#import "gm_native_objc_counters.h"
#import "gm_native_objc_icb.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_stencil.h"
#import "gm_native_objc_texture.h"

using gm::native::mtl::make_native_objc_error;

static NSString *const kGmMipSource = @""
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct V { float4 p [[position]]; };\n"
    "vertex V mip_vs(uint i [[vertex_id]]) {\n"
    "  return V{float4(float((i << 1) & 2) * 2 - 1, float(i & 2) * 2 - 1, 0, 1)};\n"
    "}\n"
    "fragment float4 mip_fs(V v [[stage_in]], constant float2 &inv [[buffer(0)]],\n"
    "                       texture2d<float> src [[texture(0)]]) {\n"
    "  constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
    "  return src.sample(s, v.p.xy * inv, level(0));\n"
    "}\n"
    "static float3 to_srgb(float3 c) {\n"
    "  return select(1.055 * pow(c, 1.0 / 2.4) - 0.055, c * 12.92, c <= 0.0031308);\n"
    "}\n"
    "kernel void mip_3d(texture3d<float> src [[texture(0)]],\n"
    "                   texture3d<float, access::write> dst [[texture(1)]],\n"
    "                   constant uint &srgb [[buffer(0)]],\n"
    "                   uint3 p [[thread_position_in_grid]]) {\n"
    "  constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
    "  float3 size = float3(dst.get_width(), dst.get_height(), dst.get_depth());\n"
    "  float4 c = src.sample(s, (float3(p) + 0.5) / size, level(0));\n"
    "  if (srgb != 0) c.rgb = to_srgb(c.rgb);\n"
    "  dst.write(c, p);\n"
    "}\n";

/* Pipelines are built once per device and destination format (0 = 3D kernel). */
static id gm_mip_pipeline(GarnetDevice *device, MTLPixelFormat format, NSError **error) {
    static char key;
    @synchronized (device) {
        NSMutableDictionary *cache = objc_getAssociatedObject(device, &key);
        if (!cache) {
            cache = [NSMutableDictionary dictionary];
            objc_setAssociatedObject(device, &key, cache, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        id state = cache[@(format)];
        if (state) return state;
        id<MTLLibrary> lib = cache[@"library"];
        if (!lib) {
            lib = [(id<MTLDevice>)device newLibraryWithSource:kGmMipSource options:nil error:error];
            if (!lib) return nil;
            cache[@"library"] = lib;
        }
        if (format == MTLPixelFormatInvalid) {
            state = [(id<MTLDevice>)device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"mip_3d"]
                                                                         error:error];
        } else {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"mip_vs"];
            pd.fragmentFunction = [lib newFunctionWithName:@"mip_fs"];
            pd.colorAttachments[0].pixelFormat = format;
            state = [(id<MTLDevice>)device newRenderPipelineStateWithDescriptor:pd error:error];
        }
        if (state) cache[@(format)] = state;
        return state;
    }
}

static MTLSize gm_level_size(GarnetNativeTexture *tex, NSUInteger level) {
    return MTLSizeMake(std::max<NSUInteger>(1u, tex.width >> level),
                       std::max<NSUInteger>(1u, tex.height >> level),
                       std::max<NSUInteger>(1u, tex.depth >> level));
}

@implementation GarnetNativeBlitCommandEncoder (GarnetNativeSpi)

- (NSUInteger)getType { return 1u; }
/* Debug groups only label captures; there is no GPU-visible effect. */
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

/* Storage layouts are already coherent for both CPU and GPU access, so these hints
 * require no work. */
- (void)optimizeContentsForCPUAccess:(id)texture { (void)texture; }
- (void)optimizeContentsForGPUAccess:(id)texture { (void)texture; }
- (void)optimizeContentsForCPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)texture; (void)slice; (void)level;
}
- (void)optimizeContentsForGPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)texture; (void)slice; (void)level;
}
- (void)optimizeIndirectCommandBuffer:(id)buffer withRange:(NSRange)range { (void)buffer; (void)range; }

- (void)generateMipmapsForTexture:(id)texture {
    GarnetNativeCommandBuffer *cmd = [self gmLiveCommandBuffer];
    if (!cmd) return;
    GarnetDevice *device = cmd.device;
    if (![texture isKindOfClass:[GarnetNativeTexture class]] ||
        static_cast<GarnetNativeTexture *>(texture).device != device) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, @"generateMipmapsForTexture: invalid texture")];
        return;
    }
    GarnetNativeTexture *tex = static_cast<GarnetNativeTexture *>(texture);
    if (tex.mipmapLevelCount < 2u) return;
    const MTLPixelFormat format = tex.pixelFormat;
    const auto *traits = gm::native::mtl::lookup_mtl_format_traits((uint32_t)format);
    const MTLTextureType type = tex.textureType;
    const bool planar = type == MTLTextureType2D || type == MTLTextureType2DArray ||
                        type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
    if (!traits || traits->is_integer || traits->is_depth || traits->is_stencil || traits->is_compressed ||
        tex.sampleCount != 1u || (!planar && type != MTLTextureType3D) || [tex gmIsReadOnly]) {
        [cmd gmRecordEncodeError:make_native_objc_error(
            5, @"generateMipmapsForTexture: requires a filterable, renderable 2D, array, cube or 3D texture")];
        return;
    }
    if ([tex gmHasIoSurface]) [cmd gmMarkIoSurfaceWrite];
    [cmd gmRetainInFlight:tex];

    /* A 3D level is written through a linear view; the kernel applies the transfer curve. */
    const uint32_t srgb = (!planar && traits->is_srgb) ? 1u : 0u;
    const MTLPixelFormat writeFormat = !srgb ? format
        : format == MTLPixelFormatRGBA8Unorm_sRGB ? MTLPixelFormatRGBA8Unorm
        : format == MTLPixelFormatBGRA8Unorm_sRGB ? MTLPixelFormatBGRA8Unorm
        : format == MTLPixelFormatR8Unorm_sRGB ? MTLPixelFormatR8Unorm
        : format == MTLPixelFormatRG8Unorm_sRGB ? MTLPixelFormatRG8Unorm : format;

    NSError *error = nil;
    id state = gm_mip_pipeline(device, planar ? format : MTLPixelFormatInvalid, &error);
    if (!state) {
        [cmd gmRecordEncodeError:error ?: make_native_objc_error(4, @"mipmap pipeline creation failed")];
        return;
    }
    const NSUInteger slices = planar ? [tex gmValidatedDesc].effective_slices : 1u;
    for (NSUInteger level = 1u; level < tex.mipmapLevelCount; ++level) {
        const MTLSize size = gm_level_size(tex, level);
        for (NSUInteger slice = 0u; slice < slices; ++slice) {
            id source = [tex newTextureViewWithPixelFormat:format
                                               textureType:planar ? MTLTextureType2D : MTLTextureType3D
                                                    levels:NSMakeRange(level - 1u, 1u)
                                                    slices:NSMakeRange(slice, 1u)];
            if (!source) {
                [cmd gmRecordEncodeError:make_native_objc_error(4, @"mipmap source view failed")];
                return;
            }
            if (planar) {
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = (id<MTLTexture>)tex;
                pass.colorAttachments[0].level = level;
                pass.colorAttachments[0].slice = slice;
                pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                GarnetNativeRenderCommandEncoder *enc = [[GarnetNativeRenderCommandEncoder alloc]
                    initWithCommandBuffer:cmd device:device descriptor:pass error:&error];
                if (!enc) {
                    [cmd gmRecordEncodeError:error ?: make_native_objc_error(4, @"mipmap render pass failed")];
                    return;
                }
                const float inv[2] = {1.0f / size.width, 1.0f / size.height};
                [enc setRenderPipelineState:state];
                [enc setFragmentBytes:inv length:sizeof(inv) atIndex:0];
                [enc setFragmentTexture:source atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            } else {
                id target = [tex newTextureViewWithPixelFormat:writeFormat textureType:MTLTextureType3D
                                                        levels:NSMakeRange(level, 1u) slices:NSMakeRange(0u, 1u)];
                if (!target) {
                    [cmd gmRecordEncodeError:make_native_objc_error(4, @"mipmap target view failed")];
                    return;
                }
                [(GarnetNativeTexture *)source gmAllowShaderAccess];
                [(GarnetNativeTexture *)target gmAllowShaderAccess];
                GarnetNativeComputeCommandEncoder *enc =
                    [[GarnetNativeComputeCommandEncoder alloc] initWithCommandBuffer:cmd device:device];
                [enc setComputePipelineState:state];
                [enc setTexture:source atIndex:0];
                [enc setTexture:target atIndex:1];
                [enc setBytes:&srgb length:sizeof(srgb) atIndex:0];
                [enc dispatchThreads:size threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
                [enc endEncoding];
            }
        }
    }
}

- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
              toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
             sliceCount:(NSUInteger)sliceCount
             levelCount:(NSUInteger)levelCount {
    GarnetNativeCommandBuffer *cmd = [self gmLiveCommandBuffer];
    if (!cmd) return;
    if (![sourceTexture isKindOfClass:[GarnetNativeTexture class]] ||
        ![destinationTexture isKindOfClass:[GarnetNativeTexture class]]) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, @"copyFromTexture: requires textures")];
        return;
    }
    GarnetNativeTexture *src = static_cast<GarnetNativeTexture *>(sourceTexture);
    GarnetNativeTexture *dst = static_cast<GarnetNativeTexture *>(destinationTexture);
    if (src.pixelFormat != dst.pixelFormat) {
        [cmd gmRecordEncodeError:make_native_objc_error(
            5, @"copyFromTexture: source and destination pixel formats must match")];
        return;
    }
    const NSUInteger srcSlices = [src gmValidatedDesc].effective_slices;
    const NSUInteger dstSlices = [dst gmValidatedDesc].effective_slices;
    if (sourceLevel > src.mipmapLevelCount || levelCount > src.mipmapLevelCount - sourceLevel ||
        destinationLevel > dst.mipmapLevelCount || levelCount > dst.mipmapLevelCount - destinationLevel ||
        sourceSlice > srcSlices || sliceCount > srcSlices - sourceSlice ||
        destinationSlice > dstSlices || sliceCount > dstSlices - destinationSlice) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, @"copyFromTexture: slice or level range out of bounds")];
        return;
    }
    if ([src gmRootTexture] == [dst gmRootTexture] &&
        gm_native_blit_subresource_ranges_overlap(
            static_cast<uint64_t>(sourceSlice) + [src gmRootSlice],
            static_cast<uint64_t>(destinationSlice) + [dst gmRootSlice],
            static_cast<uint64_t>(sliceCount),
            static_cast<uint64_t>(sourceLevel) + [src gmRootLevel],
            static_cast<uint64_t>(destinationLevel) + [dst gmRootLevel],
            static_cast<uint64_t>(levelCount))) {
        [cmd gmRecordEncodeError:make_native_objc_error(
            5, @"copyFromTexture: source and destination subresource ranges overlap")];
        return;
    }
    for (NSUInteger l = 0u; l < levelCount; ++l) {
        const MTLSize size = gm_level_size(src, sourceLevel + l);
        const MTLSize other = gm_level_size(dst, destinationLevel + l);
        if (size.width != other.width || size.height != other.height || size.depth != other.depth) {
            [cmd gmRecordEncodeError:make_native_objc_error(5, @"copyFromTexture: level sizes differ")];
            return;
        }
        for (NSUInteger s = 0u; s < sliceCount; ++s) {
            [(id<MTLBlitCommandEncoder>)self copyFromTexture:src
                                                 sourceSlice:sourceSlice + s
                                                 sourceLevel:sourceLevel + l
                                                sourceOrigin:MTLOriginMake(0, 0, 0)
                                                  sourceSize:size
                                                   toTexture:(id<MTLTexture>)dst
                                            destinationSlice:destinationSlice + s
                                            destinationLevel:destinationLevel + l
                                           destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
    }
}

/* Copies every level pair of equal size, over the slices both textures have. */
- (void)copyFromTexture:(id)sourceTexture toTexture:(id)destinationTexture {
    GarnetNativeCommandBuffer *cmd = [self gmLiveCommandBuffer];
    if (!cmd) return;
    if (![sourceTexture isKindOfClass:[GarnetNativeTexture class]] ||
        ![destinationTexture isKindOfClass:[GarnetNativeTexture class]]) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, @"copyFromTexture:toTexture: requires textures")];
        return;
    }
    GarnetNativeTexture *src = static_cast<GarnetNativeTexture *>(sourceTexture);
    GarnetNativeTexture *dst = static_cast<GarnetNativeTexture *>(destinationTexture);
    for (NSUInteger sl = 0u; sl < src.mipmapLevelCount; ++sl) {
        const MTLSize a = gm_level_size(src, sl);
        for (NSUInteger dl = 0u; dl < dst.mipmapLevelCount; ++dl) {
            const MTLSize b = gm_level_size(dst, dl);
            if (a.width != b.width || a.height != b.height || a.depth != b.depth) continue;
            const NSUInteger levels = std::min(src.mipmapLevelCount - sl, dst.mipmapLevelCount - dl);
            const NSUInteger slices = std::min<NSUInteger>([src gmValidatedDesc].effective_slices,
                                                           [dst gmValidatedDesc].effective_slices);
            [self copyFromTexture:src sourceSlice:0 sourceLevel:sl toTexture:dst
                 destinationSlice:0 destinationLevel:dl sliceCount:slices levelCount:levels];
            return;
        }
    }
    [cmd gmRecordEncodeError:make_native_objc_error(5, @"copyFromTexture:toTexture: no matching level sizes")];
}

- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
                options:(MTLBlitOption)options {
    if (options != MTLBlitOptionNone) {
        GarnetNativeCommandBuffer *cmd = [self gmLiveCommandBuffer];
        if (cmd) {
            gm::native::mtl::record_depth_stencil_texture_copy(cmd, sourceTexture, sourceSlice, sourceLevel,
                sourceOrigin, destinationTexture, destinationSlice, destinationLevel, destinationOrigin,
                sourceSize, options);
        }
        return;
    }
    [(id<MTLBlitCommandEncoder>)self copyFromTexture:sourceTexture
                                         sourceSlice:sourceSlice sourceLevel:sourceLevel
                                        sourceOrigin:sourceOrigin sourceSize:sourceSize
                                           toTexture:destinationTexture
                                    destinationSlice:destinationSlice destinationLevel:destinationLevel
                                   destinationOrigin:destinationOrigin];
}

- (void)resolveCounters:(id)sampleBuffer
                inRange:(NSRange)range
      destinationBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset {
    GarnetNativeCommandBuffer *cmd = [self gmLiveCommandBuffer];
    if (!cmd) return;
    GarnetDevice *device = cmd.device;
    if (![sampleBuffer isKindOfClass:[GarnetNativeCounterSampleBuffer class]] ||
        ![destinationBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, @"resolveCounters: invalid operands")];
        return;
    }
    GarnetNativeCounterSampleBuffer *samples = static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer);
    GarnetNativeBuffer *dst = static_cast<GarnetNativeBuffer *>(destinationBuffer);
    const NSUInteger stride = sizeof(MTLCounterResultTimestamp);
    if (samples.device != device || dst.device != device ||
        range.location > samples.sampleCount || range.length > samples.sampleCount - range.location ||
        destinationOffset % 8u || destinationOffset > dst.length ||
        range.length > (dst.length - destinationOffset) / stride) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, @"resolveCounters: range out of bounds")];
        return;
    }
    if (!range.length) return;
    /* Ticks are converted on the CPU once the samples have retired, then copied on
     * the GPU so private destinations work too. */
    id<MTLBuffer> staging = [(id<MTLDevice>)device newBufferWithLength:range.length * stride
                                                               options:MTLResourceStorageModeShared];
    if (!staging) {
        [cmd gmRecordEncodeError:make_native_objc_error(4, @"resolveCounters: staging allocation failed")];
        return;
    }
    [cmd gmAppendExternalBatch:^NSError * _Nullable {
        NSData *data = [samples gmResolveForBlit:range];
        if (data.length != staging.length) return make_native_objc_error(4, @"resolveCounters failed");
        memcpy(staging.contents, data.bytes, data.length);
        return nil;
    }];
    [(id<MTLBlitCommandEncoder>)self copyFromBuffer:staging sourceOffset:0 toBuffer:(id<MTLBuffer>)dst
                                  destinationOffset:destinationOffset size:staging.length];
}

/* Indirect command slots are plain GPU memory: copy and reset them on the GPU. */
- (GarnetNativeIndirectCommandBuffer *)gmIcb:(id)icb range:(NSRange)range command:(GarnetNativeCommandBuffer *)cmd {
    GarnetNativeIndirectCommandBuffer *buffer = [icb isKindOfClass:[GarnetNativeIndirectCommandBuffer class]]
        ? static_cast<GarnetNativeIndirectCommandBuffer *>(icb) : nil;
    if (!buffer || buffer.device != cmd.device || range.location > [buffer gmMaxCommandCount] ||
        range.length > [buffer gmMaxCommandCount] - range.location) {
        [cmd gmRecordEncodeError:make_native_objc_error(5, @"invalid indirect command buffer or range")];
        return nil;
    }
    return buffer;
}

- (void)resetCommandsInBuffer:(id)icb withRange:(NSRange)range {
    GarnetNativeCommandBuffer *cmd = [self gmLiveCommandBuffer];
    if (!cmd) return;
    GarnetNativeIndirectCommandBuffer *buffer = [self gmIcb:icb range:range command:cmd];
    if (!buffer || !range.length) return;
    if ([buffer gmIsSparse]) {
        /* The commands live in host memory; reset them when the buffer executes. */
        [cmd gmAppendExternalBatch:^NSError * _Nullable {
            [buffer resetWithRange:range];
            return nil;
        }];
        return;
    }
    [cmd gmRetainInFlight:buffer];
    gm::native::mtl::BlitFillItem item;
    [buffer gmMarkGpuWritable];
    item.dstVA = [buffer gmGpuAddress] + static_cast<uint64_t>(range.location) * [buffer gmSlotStrideBytes];
    item.size = static_cast<uint64_t>(range.length) * [buffer gmSlotStrideBytes];
    [cmd gmAppendBlitFill:std::move(item)];
}

- (void)copyIndirectCommandBuffer:(id)source
                      sourceRange:(NSRange)range
                      destination:(id)destination
                 destinationIndex:(NSUInteger)destinationIndex {
    GarnetNativeCommandBuffer *cmd = [self gmLiveCommandBuffer];
    if (!cmd) return;
    GarnetNativeIndirectCommandBuffer *src = [self gmIcb:source range:range command:cmd];
    if (!src) return;
    GarnetNativeIndirectCommandBuffer *dst =
        [self gmIcb:destination range:NSMakeRange(destinationIndex, range.length) command:cmd];
    if (!dst || !range.length) return;
    const bool overlappingSelf = src == dst && gm_native_icb_ranges_overlap(
        range.location, destinationIndex, range.length);
    if ([src gmSlotStrideBytes] != [dst gmSlotStrideBytes] ||
        [src gmCommandTypes] != [dst gmCommandTypes] ||
        [src gmMaxVertexBufferBindCount] != [dst gmMaxVertexBufferBindCount] ||
        [src gmMaxFragmentBufferBindCount] != [dst gmMaxFragmentBufferBindCount]) {
        [cmd gmRecordEncodeError:make_native_objc_error(
            5, @"copyIndirectCommandBuffer: incompatible layouts")];
        return;
    }
    if (NSError *deferred = [src gmDeferredError]) {
        [cmd gmRecordEncodeError:deferred];
        return;
    }
    /* Executing a patch command reads its CPU record while it is encoded, so those
     * copies cannot wait for the GPU. */
    if ([src gmHasRecordedPatches]) {
        [dst gmHostCopyFrom:src range:range at:destinationIndex];
        return;
    }
    if (overlappingSelf && ([src gmIsSparse] || [dst gmIsSparse])) {
        [dst gmHostCopyFrom:src range:range at:destinationIndex];
        return;
    }
    if ([src gmIsSparse] || [dst gmIsSparse]) {
        /* One side lives in host memory; copy when the buffer executes. */
        [cmd gmAppendExternalBatch:^NSError * _Nullable {
            [dst gmHostCopyFrom:src range:range at:destinationIndex];
            return nil;
        }];
        return;
    }
    if (overlappingSelf) {
        NSError *allocErr = nil;
        const uint64_t bytes = static_cast<uint64_t>(range.length) * [src gmSlotStrideBytes];
        GarnetNativeBuffer *staging = [[GarnetNativeBuffer alloc]
            initWithCore:[cmd gmCore] device:cmd.device length:static_cast<NSUInteger>(bytes)
                  bytes:nil options:MTLResourceStorageModePrivate error:&allocErr];
        if (!staging) {
            [cmd gmRecordEncodeError:allocErr ?: make_native_objc_error(
                4, @"copyIndirectCommandBuffer: overlap staging allocation failed")];
            return;
        }
        [cmd gmRetainInFlight:src];
        [cmd gmRetainInFlight:dst];
        [cmd gmRetainInFlight:staging];
        [dst gmMarkGpuWritable];
        gm::native::mtl::BlitCopyItem first{};
        first.srcVA = [src gmGpuAddress] + static_cast<uint64_t>(range.location) * [src gmSlotStrideBytes];
        first.dstVA = staging.gpuAddress;
        first.size = bytes;
        [cmd gmAppendBlitCopy:std::move(first)];
        [cmd gmAppendBarrier];
        gm::native::mtl::BlitCopyItem second{};
        second.srcVA = staging.gpuAddress;
        second.dstVA = [dst gmGpuAddress] + static_cast<uint64_t>(destinationIndex) * [dst gmSlotStrideBytes];
        second.size = bytes;
        [cmd gmAppendBlitCopy:std::move(second)];
        return;
    }
    [cmd gmRetainInFlight:src];
    [cmd gmRetainInFlight:dst];
    gm::native::mtl::BlitCopyItem item;
    [dst gmMarkGpuWritable];
    item.srcVA = [src gmGpuAddress] + static_cast<uint64_t>(range.location) * [src gmSlotStrideBytes];
    item.dstVA = [dst gmGpuAddress] + static_cast<uint64_t>(destinationIndex) * [dst gmSlotStrideBytes];
    item.size = static_cast<uint64_t>(range.length) * [src gmSlotStrideBytes];
    [cmd gmAppendBlitCopy:std::move(item)];
}

@end
