// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

/* Buffer<->texture and texture<->texture copies. Linear surfaces are plain memory and go to
 * SDMA; tiled single-level surfaces take the SDMA tiled packets where those apply; everything
 * else is a compute copy through raw image views. Depth and stencil are handled elsewhere. */

#import "gm_native_objc_texture.h"
#import "gm_native_objc_objects_internal.h"
#include "gm_native_copy_pure.h"
#include "gm_native_hybrid_blit.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

namespace gm::native::mtl {

namespace {

static bool single_level_2d(GarnetNativeTexture *tex) {
    const auto &td = [tex gmValidatedDesc];
    const auto &sl = [tex gmSurfaceLayout];
    return sl.valid && !sl.is_linear && sl.desc.texture_type == TextureType::Tex2D &&
           sl.desc.mipmap_levels == 1 && sl.desc.sample_count == 1 &&
           sl.desc.width == td.width && sl.desc.height == td.height;
}

static gm::native::hybrid::TexSurfaceDesc make_tex_surface_desc(
    GarnetNativeTexture *tex, uint32_t mipLevel, uint32_t slice) {
    const auto &td = [tex gmValidatedDesc];
    const auto &sl = [tex gmSurfaceLayout];
    const bool isLinear = [tex gmIsLinear] && (!sl.valid || sl.is_linear);
    gm::native::hybrid::TexSurfaceDesc s{};
    s.single_level_2d = single_level_2d(tex);
    s.tile_swizzle = sl.tile_swizzle;
    s.gpu_va = [tex gmBaseGpuVA];
    s.width = td.width;
    s.height = td.height;
    s.depth = td.depth;
    s.array_layers = td.effective_slices;
    s.mip_level = mipLevel;
    s.array_slice = slice;
    s.sample_count = td.sample_count;
    s.mtl_pixel_format = td.pixel_format;
    s.bpp = td.bpe;
    s.block_dim = td.blk_w ? td.blk_w : 1u;
    s.swizzle_mode = sl.valid
        ? sl.swizzle_mode
        : (isLinear ? gm::native::kAddr3Linear : GM_NATIVE_SDMA7_SW_64KB_2D);
    s.is_linear = isLinear;
    s.is_private = (td.storage_mode == MtlStorageMode::Private);
    s.has_dcc = sl.valid && sl.gfx12_dcc_enabled;
    s.is_depth = td.is_depth;
    s.is_stencil = td.is_stencil;
    s.is_read_only = false;
    return s;
}

static gm_native_blit_buf_tex_req_t make_buf_tex_req(
    gm_native_blit_tex_dir_t dir,
    GarnetNativeBuffer *buf,
    uint64_t bufOffset,
    uint64_t bytesPerRow,
    uint64_t bytesPerImage,
    GarnetNativeTexture *tex,
    uint32_t slice,
    uint32_t level,
    MTLOrigin origin,
    MTLSize size) {
    const auto &td = [tex gmValidatedDesc];
    const auto &sl = [tex gmSurfaceLayout];
    const bool isLinear = [tex gmIsLinear] && (!sl.valid || sl.is_linear);
    gm_native_blit_buf_tex_req_t rq{};
    rq.dir = dir;
    rq.buf_bo_id = [buf gmBaseGpuVA];
    rq.buf_gpu_va = [buf gmBaseGpuVA];
    rq.buf_offset = bufOffset;
    rq.buf_len = static_cast<uint64_t>(buf.length);
    rq.bytes_per_row = bytesPerRow;
    rq.bytes_per_image = bytesPerImage;
    rq.tex_bo_id = [tex gmBaseGpuVA];
    rq.tex_gpu_va = [tex gmBaseGpuVA];
    rq.tex_width = td.width;
    rq.tex_height = td.height;
    rq.tex_depth = td.depth;
    rq.tex_array_layers = td.effective_slices;
    rq.mip_level = level;
    rq.array_slice = slice;
    rq.origin_x = static_cast<uint32_t>(origin.x);
    rq.origin_y = static_cast<uint32_t>(origin.y);
    rq.origin_z = static_cast<uint32_t>(origin.z);
    rq.width = static_cast<uint32_t>(size.width);
    rq.height = static_cast<uint32_t>(size.height);
    rq.depth = static_cast<uint32_t>(size.depth);
    rq.bpp = td.bpe;
    rq.block_dim = td.blk_w ? td.blk_w : 1u;
    rq.tex_is_linear = isLinear;
    rq.tex_has_dcc = sl.valid && sl.gfx12_dcc_enabled;
    if (single_level_2d(tex)) {
        rq.tex_swizzle_mode = sl.swizzle_mode;
        rq.tile_swizzle = sl.tile_swizzle;
    }
    rq.dst_read_only = false;
    return rq;
}

static constexpr uint64_t kAsyncBlitTimeoutNs = 10000000000ull;

/* The copy must read what the CPU last stored in a shared surface. */
static void begin_copy_surfaces(GarnetNativeTexture *dst, const std::vector<id> &used) {
    for (id object : used) {
        if (object != dst && [object isKindOfClass:GarnetNativeTexture.class])
            [(GarnetNativeTexture *)object gmBeginIoSurfaceUse:NO overwrite:NO];
    }
    [dst gmBeginIoSurfaceUse:YES overwrite:NO];
}

static void finish_copy_surfaces(GarnetNativeTexture *dst, bool submitted, RenderPassSubmitOut &out) {
    if (!dst || ![dst gmHasIoSurface]) return;
    if (!submitted) {
        [dst gmAbandonIoSurfaceWrite];
        return;
    }
    out.post_retire_block = [^(BOOL confirmed) {
        if (confirmed) {
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            [dst gmSyncToIoSurfaceWithError:nil];
        } else {
            [dst gmAbandonIoSurfaceWrite];
        }
    } copy];
}

static NSError *submit_tiled_copy_async(GarnetDeviceCore &core,
                                        const hybrid::TiledSdmaPacket &packet,
                                        GarnetNativeTexture *syncDst,
                                        std::vector<id> retained,
                                        RenderPassSubmitOut &out) {
    uint64_t seq = 0ull;
    NativeSubmitResult res;
    begin_copy_surfaces(syncDst, retained);
    {
        std::lock_guard<std::mutex> lock(core.runnerMutex);
        res = core.runner->run_sdma_tiled_sub_window_async(packet, kAsyncBlitTimeoutNs, seq);
    }
    out.retained_objects = std::move(retained);
    if (seq != 0ull) out.ticket = {gm::native::PendingGpuEngine::Sdma, seq, 0ull};
    finish_copy_surfaces(syncDst, seq != 0ull, out);
    if (!res.ok) {
        return make_native_objc_error(4, [NSString stringWithFormat:@"SDMA tiled copy failed: %s",
                                                                    res.error.c_str()]);
    }
    if (seq == 0ull) {
        return make_native_objc_error(4, @"SDMA tiled copy missing GPU retirement ticket");
    }
    if (syncDst) [syncDst gmInvalidateHiZ];
    return nil;
}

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

static NSError *submit_memory_copy(GarnetDeviceCore &core, const copy::MemRegion &src,
                                   const copy::MemRegion &dst, const copy::Extent &extent, uint32_t bpe,
                                   GarnetNativeTexture *syncDst, std::vector<id> retained,
                                   RenderPassSubmitOut &out) {
    begin_copy_surfaces(syncDst, retained);
    out.retained_objects = std::move(retained);
    uint64_t lastSeq = 0ull;
    struct Finish {
        GarnetNativeTexture *dst;
        const uint64_t &seq;
        RenderPassSubmitOut &out;
        ~Finish() { finish_copy_surfaces(dst, seq != 0ull, out); }
    } finish{syncDst, lastSeq, out};

    const auto check = [&](const NativeSubmitResult &res, uint64_t seq) -> NSError * {
        if (seq != 0ull) {
            lastSeq = seq;
            out.ticket = {gm::native::PendingGpuEngine::Sdma, seq, 0ull};
        }
        if (!res.ok)
            return make_native_objc_error(4, [NSString stringWithFormat:@"SDMA copy failed: %s", res.error.c_str()]);
        if (seq == 0ull) return make_native_objc_error(4, @"SDMA copy missing GPU retirement ticket");
        return nil;
    };

    gm_native_sdma7_linear_sw_op_t window;
    hybrid::LinearSdmaPacket packet{};
    if (copy::sdma_window(src, dst, extent, bpe, window) &&
        hybrid::build_linear_sub_window_packet(window, packet)) {
        uint64_t seq = 0ull;
        NativeSubmitResult res;
        {
            std::lock_guard<std::mutex> lock(core.runnerMutex);
            res = core.runner->run_sdma_linear_sub_window_async(packet, kAsyncBlitTimeoutNs, seq);
        }
        if (NSError *failure = check(res, seq)) return failure;
    } else {
        const auto rows = copy::row_copies<NativeComputeRunner::NativeSdmaCopySpec>(src, dst, extent, bpe);
        for (size_t first = 0; first < rows.size(); first += kMaxSdmaCopiesPerBatch) {
            const std::vector<NativeComputeRunner::NativeSdmaCopySpec> chunk(
                rows.begin() + first, rows.begin() + std::min<size_t>(rows.size(), first + kMaxSdmaCopiesPerBatch));
            uint64_t seq = 0ull;
            NativeSubmitResult res;
            {
                std::lock_guard<std::mutex> lock(core.runnerMutex);
                res = core.runner->run_sdma_copies_async(chunk, kAsyncBlitTimeoutNs, seq);
            }
            if (NSError *failure = check(res, seq)) return failure;
        }
    }
    if (syncDst) [syncDst gmInvalidateHiZ];
    return nil;
}

/* Compute copies run as external batches so earlier SDMA tickets drain first. */
static void append_image_copy(GarnetNativeCommandBuffer *cmd, const CopyEnd &src, const CopyEnd &dst,
                              const copy::Extent &extent, uint32_t bpe, GarnetNativeTexture *syncDst,
                              std::vector<id> used) {
    auto core = [cmd gmCore];
    /* Blocks capture references as references: take copies. */
    const CopyEnd from = src, to = dst;
    const copy::Extent region = extent;
    [cmd gmAppendExternalBatch:^NSError * _Nullable {
        begin_copy_surfaces(syncDst, used);
        NSError *failure = submit_image_copy(*core, from, to, region, bpe);
        if (syncDst && [syncDst gmHasIoSurface]) {
            if (failure) [syncDst gmAbandonIoSurfaceWrite];
            else [syncDst gmSyncToIoSurfaceWithError:nil];
        }
        if (!failure && syncDst) [syncDst gmInvalidateHiZ];
        return failure;
    }];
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
    BufTexCopyValidation v;
    std::string err;
    const auto st = validate_buf_tex_copy(
        upload, static_cast<uint64_t>(buf.length), offset, bytesPerRow, bytesPerImage, td, slice, level,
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
    const copy::MemRegion memory{[buf gmBaseGpuVA] + v.buf_start_offset, v.buf_row_stride, v.buf_img_stride};

    /* Unmapped pages of sparse resources are only touched by shaders, through their PRT mappings. */
    const bool sparse = tex.isSparse || [buf gmSparse];
    if (is_linear_texture(tex) && !sparse) {
        copy::MemRegion texels;
        if (!linear_memory(tex, level, slice, x, y, z, texels)) {
            reject(5, @"subresource out of range");
            return;
        }
        const uint32_t bpe = td.bpe;
        [cmdBuf gmAppendAsyncWorkBatch:^NSError * _Nullable (RenderPassSubmitOut &out) {
            return submit_memory_copy(*core, upload ? memory : texels, upload ? texels : memory, extent, bpe,
                                      syncDst, {buf, tex}, out);
        }];
        return;
    }
    if (size.depth == 1u && !sparse) {
        const auto req = make_buf_tex_req(upload ? GM_NATIVE_BLIT_BUF_TO_TEX : GM_NATIVE_BLIT_TEX_TO_BUF, buf,
                                          offset, bytesPerRow, bytesPerImage, tex, static_cast<uint32_t>(slice),
                                          static_cast<uint32_t>(level), origin, size);
        /* Fail-closed SDMA engine count until radeon_info exposes IPBlock::SDMA1 discovery. */
        const auto plan = hybrid::plan_buf_tex_blit_route(req, false, false, 1u);
        if (plan.route == hybrid::BufTexBlitRouteKind::SdmaTiledSubWindow) {
            const auto packet = plan.tiled;
            [cmdBuf gmAppendAsyncWorkBatch:^NSError * _Nullable (RenderPassSubmitOut &out) {
                return submit_tiled_copy_async(*core, packet, syncDst, {buf, tex}, out);
            }];
            return;
        }
    }
    CopyEnd image, linear;
    image.texture = tex;
    image.level = level;
    image.slice = slice;
    image.x = x;
    image.y = y;
    image.z = z;
    linear.mem = memory;
    append_image_copy(cmdBuf, upload ? linear : image, upload ? image : linear, extent, td.bpe, syncDst,
                      {buf, tex});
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
    if ([src gmRootTexture] == [dst gmRootTexture] &&
        sourceLevel + [src gmRootLevel] == destinationLevel + [dst gmRootLevel] &&
        sourceSlice + [src gmRootSlice] == destinationSlice + [dst gmRootSlice] &&
        !apart(sourceOrigin.x, destinationOrigin.x, sourceSize.width) &&
        !apart(sourceOrigin.y, destinationOrigin.y, sourceSize.height) &&
        !apart(sourceOrigin.z, destinationOrigin.z, sourceSize.depth)) {
        [cmdBuf gmRecordEncodeError:make_native_objc_error(
            5, @"copyFromTexture:toTexture: source and destination regions overlap")];
        return;
    }
    if ([dst gmHasIoSurface]) [cmdBuf gmMarkIoSurfaceWrite];

    auto core = [cmdBuf gmCore];
    const copy::Extent extent{copy::blocks(static_cast<uint32_t>(sourceSize.width), sd.blk_w),
                              copy::blocks(static_cast<uint32_t>(sourceSize.height), sd.blk_h),
                              static_cast<uint32_t>(sourceSize.depth)};
    CopyEnd from, to;
    const bool srcLinear = is_linear_texture(src), dstLinear = is_linear_texture(dst);
    const auto end = [&](CopyEnd &e, bool linear, GarnetNativeTexture *tex, NSUInteger slice,
                         NSUInteger level, MTLOrigin origin) {
        const uint32_t x = static_cast<uint32_t>(origin.x) / sd.blk_w;
        const uint32_t y = static_cast<uint32_t>(origin.y) / sd.blk_h;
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
    if (srcLinear && dstLinear) {
        [cmdBuf gmAppendAsyncWorkBatch:^NSError * _Nullable (RenderPassSubmitOut &out) {
            return submit_memory_copy(*core, from.mem, to.mem, extent, bpe, dst, {src, dst}, out);
        }];
        return;
    }
    if (!srcLinear && !dstLinear && sourceSize.depth == 1u && sd.sample_count == 1u && !src.isSparse &&
        !dst.isSparse) {
        hybrid::TexCopyRouteRequest req{};
        req.src = make_tex_surface_desc(src, static_cast<uint32_t>(sourceLevel), static_cast<uint32_t>(sourceSlice));
        req.dst = make_tex_surface_desc(dst, static_cast<uint32_t>(destinationLevel), static_cast<uint32_t>(destinationSlice));
        req.src_origin_x = static_cast<uint32_t>(sourceOrigin.x);
        req.src_origin_y = static_cast<uint32_t>(sourceOrigin.y);
        req.dst_origin_x = static_cast<uint32_t>(destinationOrigin.x);
        req.dst_origin_y = static_cast<uint32_t>(destinationOrigin.y);
        req.width = static_cast<uint32_t>(sourceSize.width);
        req.height = static_cast<uint32_t>(sourceSize.height);
        req.depth = 1u;
        req.slice_count = 1u;
        req.sdma_active_instance_count = 1u;
        const auto plan = hybrid::plan_tex_copy_route(req);
        if (plan.route == hybrid::BlitRouteKind::SdmaTiledToTiled) {
            const auto packet = plan.tiled;
            [cmdBuf gmAppendAsyncWorkBatch:^NSError * _Nullable (RenderPassSubmitOut &out) {
                return submit_tiled_copy_async(*core, packet, dst, {src, dst}, out);
            }];
            return;
        }
    }
    append_image_copy(cmdBuf, from, to, extent, bpe, dst, {src, dst});
}

} // namespace gm::native::mtl
