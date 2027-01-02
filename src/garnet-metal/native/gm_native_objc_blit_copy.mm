// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

/* Buffer<->texture and texture<->texture copies, all as dispatches through raw image views;
 * linear surfaces are addressed as memory. The SDMA engine would need a CPU wait on both sides
 * of the copy. Depth and stencil are handled elsewhere. */

#import "gm_native_objc_texture.h"
#import "gm_native_objc_objects_internal.h"
#include "gm_native_copy_pure.h"
#include "gm_native_xr10_pure.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

namespace gm::native::mtl {

namespace {

/* Linear surfaces (shared, buffer backed, 1D) are addressed like buffers. */
static bool is_linear_texture(GarnetNativeTexture *tex) {
    GarnetNativeTexture *root = [tex gmRootTexture];
    const auto &sl = [root gmSurfaceLayout];
    return [root gmValidatedDesc].prefer_linear || (sl.valid && sl.is_linear);
}

/* Origin and depth slice in elements, level and slice relative to `tex`. */
static bool linear_memory(GarnetNativeTexture *tex, NSUInteger level, NSUInteger slice,
                          uint32_t x, uint32_t y, uint32_t z, copy::MemRegion &out) {
    GarnetNativeTexture *root = [tex gmRootTexture];
    const auto &td = [root gmValidatedDesc];
    const NSUInteger l = level + [tex gmRootLevel];
    const NSUInteger s = slice + [tex gmRootSlice];
    if (l >= td.mipmap_levels || s >= td.effective_slices) return false;
    uint64_t base = [root gmBaseGpuVA], row = 0, image = 0;
    if (td.prefer_linear) {
        const auto &tl = [root gmLinearLayout];
        if (l >= tl.mips.size()) return false;
        base += s * tl.slice_stride_bytes + tl.mips[l].byte_offset;
        row = tl.mips[l].pitch_bytes;
        image = tl.mips[l].slice_bytes;
    } else {
        /* Private but linear: the placement is the surface library's. */
        const auto &sl = [root gmSurfaceLayout];
        uint64_t offset = 0;
        uint32_t pitch = 0;
        sl.linear_level(static_cast<uint32_t>(l), offset, pitch);
        base += s * sl.surf_slice_size + offset;
        row = static_cast<uint64_t>(pitch) * td.bpe;
        image = td.depth > 1u ? sl.surf_slice_size
                              : row * copy::blocks(std::max(1u, td.height >> l), td.blk_h);
    }
    out = copy::linear_region(base, row, image, x, y, z, td.bpe);
    return true;
}

static void append_image_copy(GarnetNativeCommandBuffer *cmd, const CopyEnd &src, const CopyEnd &dst,
                              const copy::Extent &extent, uint32_t bpe, GarnetNativeTexture *syncDst,
                              const std::vector<id> &used,
                              const gm_native_bo_access_t * _Nullable bufAccess = nullptr) {
    if (NSError *failure = append_image_copy_dispatch(cmd, src, dst, extent, bpe, syncDst, used, bufAccess))
        [cmd gmRecordEncodeError:failure];
}

static void append_xr10_copy(GarnetNativeCommandBuffer *cmd, uint32_t mtlFormat, bool pack,
                             const CopyEnd &src, const CopyEnd &dst, const copy::Extent &extent,
                             GarnetNativeTexture *syncDst, const std::vector<id> &used,
                             const gm_native_bo_access_t * _Nullable bufAccess = nullptr) {
    if (NSError *failure =
            append_xr10_copy_dispatch(cmd, mtlFormat, pack, src, dst, extent, syncDst, used, bufAccess))
        [cmd gmRecordEncodeError:failure];
}

static void record_buffer_texture(GarnetNativeCommandBuffer *cmdBuf, bool upload, id bufferObject,
                                  NSUInteger offset, NSUInteger bytesPerRow, NSUInteger bytesPerImage,
                                  id textureObject, NSUInteger slice, NSUInteger level, MTLOrigin origin,
                                  MTLSize size) {
    NSString *name = upload ? @"copyFromBuffer:toTexture:" : @"copyFromTexture:toBuffer:";
    const auto reject = [&](NSInteger code, NSString *why) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(code, [NSString stringWithFormat:@"%@ %@", name, why])];
    };
    if (![bufferObject isKindOfClass:[GarnetNativeBuffer class]] ||
        ![textureObject isKindOfClass:[GarnetNativeTexture class]]) {
        reject(5, @"requires a native buffer and texture");
        return;
    }
    GarnetNativeBuffer *buf = static_cast<GarnetNativeBuffer *>(bufferObject);
    GarnetNativeTexture *tex = static_cast<GarnetNativeTexture *>(textureObject);
    if (buf.device != cmdBuf.device || tex.device != cmdBuf.device) {
        reject(5, @"resource belongs to another device");
        return;
    }
    const auto &td = [tex gmValidatedDesc];
    const bool isXr10 = gm::native::xr10::is_xr10_mtl_format(td.pixel_format);
    const uint32_t callerBpe =
        isXr10 ? gm::native::xr10::xr10_logical_bpe(td.pixel_format) : td.bpe;
    uint64_t normalizedBpr = bytesPerRow, normalizedBpi = bytesPerImage;
    if (!gm_native_blit_normalize_texture_pitches(
            size.width, size.height, size.depth, callerBpe, td.blk_w,
            &normalizedBpr, &normalizedBpi)) {
        reject(5, @"has invalid row/image pitch");
        return;
    }
    BufTexCopyValidation v;
    std::string err;
    const auto st = validate_buf_tex_copy(
        upload, static_cast<uint64_t>(buf.length), offset, normalizedBpr, normalizedBpi, td, slice, level,
        origin.x, origin.y, origin.z, size.width, size.height, size.depth, v, err);
    if (st != MtlStatus::Ok) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(gm::native::objc_detail::status_to_err_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (v.is_noop) return;
    if (td.sample_count != 1u) {
        reject(5, @"does not take multisample textures");
        return;
    }
    if (upload ? [tex gmIsReadOnly] : [buf gmIsReadOnly]) {
        reject(5, @"destination is read-only");
        return;
    }
    GarnetNativeTexture *syncDst = upload ? tex : nil;
    if (upload && [tex gmHasIoSurface]) [cmdBuf gmMarkIoSurfaceWrite];

    auto core = [cmdBuf gmCore];
    const copy::Extent extent{copy::blocks(static_cast<uint32_t>(size.width), td.blk_w),
                              copy::blocks(static_cast<uint32_t>(size.height), td.blk_h),
                              static_cast<uint32_t>(size.depth)};
    const uint32_t x = static_cast<uint32_t>(origin.x) / td.blk_w;
    const uint32_t y = static_cast<uint32_t>(origin.y) / td.blk_h;
    const uint32_t z = static_cast<uint32_t>(origin.z);
    if (!upload) {
        (void)[buf gmTryMigrateSharedForReadbackFromNonShared:YES
                                                    dstOffset:v.buf_start_offset
                                                     copySize:v.min_buf_bytes];
    }
    const uint64_t bufBaseVA = [buf gmBaseGpuVA];
    const copy::MemRegion memory{bufBaseVA + v.buf_start_offset, v.buf_row_stride, v.buf_img_stride};
    const gm_native_bo_access_t bufAccess{
        bufBaseVA, v.buf_start_offset, v.min_buf_bytes,
        upload ? GM_NATIVE_HAZARD_ACCESS_READ : GM_NATIVE_HAZARD_ACCESS_WRITE};

    CopyEnd linear;
    linear.mem = memory;
    const bool texIsLinear = is_linear_texture(tex);
    if (isXr10) {
        CopyEnd texEnd;
        if (texIsLinear) {
            if (!linear_memory(tex, level, slice, x, y, z, texEnd.mem)) {
                reject(5, @"subresource out of range");
                return;
            }
        } else {
            texEnd.texture = tex;
            texEnd.level = level;
            texEnd.slice = slice;
            texEnd.x = x;
            texEnd.y = y;
            texEnd.z = z;
        }
        if (!gm::native::xr10::xr10_buf_tex_copy_gpu_eligible(
                td.pixel_format, td.sample_count, extent.width, extent.height, extent.depth,
                linear.mem.va, linear.mem.row_pitch, linear.mem.slice_pitch,
                texIsLinear,
                texIsLinear ? texEnd.mem.va : 0ull,
                texIsLinear ? texEnd.mem.row_pitch : 0ull,
                texIsLinear ? texEnd.mem.slice_pitch : 0ull,
                gm::native::xr10::xr10_gpu_copy_enabled())) {
            reject(5, @"requires 4-byte aligned GPU XR10 copy operands");
            return;
        }
        append_xr10_copy(cmdBuf, td.pixel_format, /*pack=*/!upload,
                         upload ? linear : texEnd, upload ? texEnd : linear,
                         extent, syncDst, {buf, tex}, &bufAccess);
        return;
    }
    if (texIsLinear) {
        CopyEnd texels;
        if (!linear_memory(tex, level, slice, x, y, z, texels.mem)) {
            reject(5, @"subresource out of range");
            return;
        }
        append_image_copy(cmdBuf, upload ? linear : texels, upload ? texels : linear, extent, td.bpe, syncDst,
                          {buf, tex}, &bufAccess);
        return;
    }
    CopyEnd image;
    image.texture = tex;
    image.level = level;
    image.slice = slice;
    image.x = x;
    image.y = y;
    image.z = z;
    append_image_copy(cmdBuf, upload ? linear : image, upload ? image : linear, extent, td.bpe, syncDst,
                      {buf, tex}, &bufAccess);
}

} // namespace

void record_blit_buf_to_tex(GarnetNativeCommandBuffer *cmdBuf,
                            id sourceBuffer, NSUInteger sourceOffset,
                            NSUInteger sourceBytesPerRow, NSUInteger sourceBytesPerImage,
                            MTLSize sourceSize, id destinationTexture,
                            NSUInteger destinationSlice, NSUInteger destinationLevel,
                            MTLOrigin destinationOrigin) {
    record_buffer_texture(cmdBuf, true, sourceBuffer, sourceOffset, sourceBytesPerRow, sourceBytesPerImage,
                          destinationTexture, destinationSlice, destinationLevel, destinationOrigin, sourceSize);
}

void record_blit_tex_to_buf(GarnetNativeCommandBuffer *cmdBuf,
                            id sourceTexture, NSUInteger sourceSlice,
                            NSUInteger sourceLevel, MTLOrigin sourceOrigin,
                            MTLSize sourceSize, id destinationBuffer,
                            NSUInteger destinationOffset, NSUInteger destinationBytesPerRow,
                            NSUInteger destinationBytesPerImage) {
    record_buffer_texture(cmdBuf, false, destinationBuffer, destinationOffset, destinationBytesPerRow,
                          destinationBytesPerImage, sourceTexture, sourceSlice, sourceLevel, sourceOrigin,
                          sourceSize);
}

void record_blit_tex_to_tex(GarnetNativeCommandBuffer *cmdBuf,
                            id sourceTexture, NSUInteger sourceSlice,
                            NSUInteger sourceLevel, MTLOrigin sourceOrigin,
                            MTLSize sourceSize, id destinationTexture,
                            NSUInteger destinationSlice, NSUInteger destinationLevel,
                            MTLOrigin destinationOrigin) {
    if (![sourceTexture isKindOfClass:[GarnetNativeTexture class]] ||
        ![destinationTexture isKindOfClass:[GarnetNativeTexture class]]) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(
            5, @"copyFromTexture:toTexture: requires GarnetNativeTexture operands")];
        return;
    }
    GarnetNativeTexture *src = static_cast<GarnetNativeTexture *>(sourceTexture);
    GarnetNativeTexture *dst = static_cast<GarnetNativeTexture *>(destinationTexture);
    if (src.device != cmdBuf.device || dst.device != cmdBuf.device) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(5, @"copyFromTexture:toTexture: texture belongs to another device")];
        return;
    }
    const auto &sd = [src gmValidatedDesc];
    const auto &dd = [dst gmValidatedDesc];
    const bool blockCompatible = gm::native::copy::block_compatible_formats(
        sd.is_compressed, sd.bpe, sd.blk_w, sd.blk_h,
        dd.is_compressed, dd.bpe, dd.blk_w, dd.blk_h);
    bool isNoop = false;
    std::string err;
    const auto st = validate_tex_tex_copy(
        sd, sourceSlice, sourceLevel, sourceOrigin.x, sourceOrigin.y, sourceOrigin.z,
        dd, destinationSlice, destinationLevel, destinationOrigin.x, destinationOrigin.y, destinationOrigin.z,
        sourceSize.width, sourceSize.height, sourceSize.depth, isNoop, err);
    if (st != MtlStatus::Ok) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(gm::native::objc_detail::status_to_err_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (isNoop) return;
    if ([dst gmIsReadOnly]) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(5, @"copyFromTexture:toTexture: destination is read-only")];
        return;
    }
    const auto apart = [](NSUInteger a, NSUInteger b, NSUInteger n) { return a + n <= b || b + n <= a; };
    const bool overlaps =
        ([src gmRootTexture] == [dst gmRootTexture] &&
         sourceLevel + [src gmRootLevel] == destinationLevel + [dst gmRootLevel] &&
         sourceSlice + [src gmRootSlice] == destinationSlice + [dst gmRootSlice] &&
         !apart(sourceOrigin.x, destinationOrigin.x, sourceSize.width) &&
         !apart(sourceOrigin.y, destinationOrigin.y, sourceSize.height) &&
         !apart(sourceOrigin.z, destinationOrigin.z, sourceSize.depth));
    if ([dst gmHasIoSurface]) [cmdBuf gmMarkIoSurfaceWrite];

    auto core = [cmdBuf gmCore];
    const uint32_t physicalBlockW = blockCompatible ?
        (sd.is_compressed ? sd.blk_w : dd.blk_w) : sd.blk_w;
    const uint32_t physicalBlockH = blockCompatible ?
        (sd.is_compressed ? sd.blk_h : dd.blk_h) : sd.blk_h;
    const copy::Extent extent{copy::blocks(static_cast<uint32_t>(sourceSize.width), physicalBlockW),
                              copy::blocks(static_cast<uint32_t>(sourceSize.height), physicalBlockH),
                              static_cast<uint32_t>(sourceSize.depth)};
    CopyEnd from, to;
    const bool srcLinear = is_linear_texture(src), dstLinear = is_linear_texture(dst);
    const auto end = [&](CopyEnd &e, bool linear, GarnetNativeTexture *tex, NSUInteger slice,
                         NSUInteger level, MTLOrigin origin) {
        const auto &td = [tex gmValidatedDesc];
        const uint32_t x = static_cast<uint32_t>(origin.x) / std::max<uint32_t>(1u, td.blk_w);
        const uint32_t y = static_cast<uint32_t>(origin.y) / std::max<uint32_t>(1u, td.blk_h);
        const uint32_t z = static_cast<uint32_t>(origin.z);
        if (linear) return linear_memory(tex, level, slice, x, y, z, e.mem);
        e.texture = tex;
        e.level = level;
        e.slice = slice;
        e.x = x;
        e.y = y;
        e.z = z;
        return true;
    };
    if (!end(from, srcLinear, src, sourceSlice, sourceLevel, sourceOrigin) ||
        !end(to, dstLinear, dst, destinationSlice, destinationLevel, destinationOrigin)) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(5, @"copyFromTexture:toTexture: subresource out of range")];
        return;
    }
    const uint32_t bpe = sd.bpe;
    if (overlaps) {
        copy::OverlapSelfBlitPlan plan{};
        if (!copy::plan_overlap_self_blit_staging(extent, bpe, plan)) {
            [cmdBuf gmRecordEncodeError:make_native_objc_error(
                5, @"copyFromTexture:toTexture: overlapping staging size invalid")];
            return;
        }
        NSError *allocErr = nil;
        GarnetNativeBuffer *staging = [[GarnetNativeBuffer alloc]
            initWithCore:core
                  device:cmdBuf.device
                  length:static_cast<NSUInteger>(plan.total_bytes)
                   bytes:nil
                 options:MTLResourceStorageModePrivate
                   error:&allocErr];
        if (!staging) {
            [cmdBuf gmRecordEncodeError:allocErr ?: make_native_objc_error(
                4, @"copyFromTexture:toTexture: overlapping staging buffer allocation failed")];
            return;
        }
        CopyEnd tmp;
        tmp.mem = {[staging gmBaseGpuVA], plan.row_pitch, plan.slice_pitch};
        append_image_copy(cmdBuf, from, tmp, extent, bpe, nil, {src, staging});
        [cmdBuf gmAppendBarrier];
        append_image_copy(cmdBuf, tmp, to, extent, bpe, dst, {staging, dst});
        return;
    }
    append_image_copy(cmdBuf, from, to, extent, bpe, dst, {src, dst});
}

} // namespace gm::native::mtl
