// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#import "gm_native_objc_texture.h"
#include "gm_native_hybrid_blit.h"
#include "gm_nir_meta_compute.h"

namespace gm::native::mtl {

static bool raw_descriptor(GarnetDeviceCore &core, GarnetNativeTexture *tex,
                           NSUInteger level, NSUInteger slice, uint32_t *out, std::string &err) {
    const auto &layout = [tex gmSurfaceLayout];
    const auto &td = [tex gmValidatedDesc];
    const auto *fmt = lookup_pixel_format(layout.desc.pixel_format);
    if (!fmt || fmt->is_depth || fmt->is_stencil || fmt->is_compressed ||
        td.is_depth || td.is_stencil || td.bpe != fmt->bpe || td.blk_w != 1 || td.blk_h != 1) {
        err = "raw blit requires an uncompressed color format";
        return false;
    }
    if (level + [tex gmRootLevel] >= layout.desc.mipmap_levels) {
        err = "raw blit mip level out of range";
        return false;
    }
    const NSUInteger effSlice = slice + [tex gmRootSlice];
    if (effSlice >= layout.desc.array_length) {
        err = "raw blit array slice out of range";
        return false;
    }

    NativeTextureViewDesc view;
    view.view_type = TextureType::Tex2D;
    view.view_format = static_cast<PixelFormat>(hybrid::raw_view_format_for_bpp(td.bpe));
    if (view.view_format == PixelFormat::Invalid) {
        err = "unsupported raw image element size";
        return false;
    }
    view.first_level = static_cast<uint32_t>(level + [tex gmRootLevel]);
    view.level_count = 1u;
    view.first_layer = static_cast<uint32_t>(effSlice);
    view.layer_count = 1u;
    view.allow_dcc = layout.gfx12_dcc_enabled;
    return core.surfaceCtx.build_image_descriptor(layout, [[tex gmRootTexture] gmBaseGpuVA], view, out, err);
}

static bool compile_copy(NativeComputeRunner &runner, bool srcImage, bool dstImage,
                         NativeCompiledKernel &kernel, std::string &err) {
    const auto family = runner.radeon_info()->family;
    auto shader = !srcImage ? gm_meta_compile_buf_to_tex2d(family)
                : !dstImage ? gm_meta_compile_tex2d_to_buf(family)
                            : gm_meta_compile_tex2d_copy(family);
    if (!shader.ok) {
        err = shader.error;
        return false;
    }
    if (shader.num_user_sgprs != (srcImage && dstImage ? 7u : 9u) ||
        shader.config.scratch_bytes_per_wave || shader.config.lds_size) {
        err = "unexpected image copy kernel ABI";
        return false;
    }
    NativeShaderUploadDesc up;
    up.name = !srcImage ? "buf_to_tex2d" : !dstImage ? "tex2d_to_buf" : "tex2d_copy";
    up.code = shader.code.data();
    up.code_dwords = shader.code.size();
    up.exec_size_bytes = shader.exec_size;
    up.wave_size = shader.wave_size;
    up.num_vgprs = shader.config.num_vgprs;
    up.num_sgprs = shader.config.num_sgprs;
    up.num_shared_vgprs = shader.config.num_shared_vgprs;
    up.float_mode = shader.config.float_mode;
    up.wgp_mode = shader.config.wgp_mode;
    up.num_user_sgprs = shader.num_user_sgprs;
    return runner.upload_compiled_shader(up, kernel, err);
}

NSError *submit_image_copy(GarnetDeviceCore &core,
                           GarnetNativeTexture *src, MTLOrigin srcOrigin, NSUInteger srcLevel,
                           GarnetNativeTexture *dst, MTLOrigin dstOrigin, NSUInteger dstLevel,
                           MTLSize size, uint64_t bufferVA, uint64_t pitch,
                           NSUInteger srcSlice, NSUInteger dstSlice) {
    if ((!src && !dst) || !size.width || !size.height || size.depth != 1 ||
        size.width > UINT16_MAX || size.height > UINT16_MAX ||
        srcOrigin.x > UINT16_MAX || srcOrigin.y > UINT16_MAX || srcOrigin.z ||
        dstOrigin.x > UINT16_MAX || dstOrigin.y > UINT16_MAX || dstOrigin.z)
        return make_native_objc_error(5, @"invalid 2D blit region");

    NativeComputeRunner::ImageCopy copy;
    copy.width = static_cast<uint32_t>(size.width);
    copy.height = static_cast<uint32_t>(size.height);
    std::string err;
    if ((src && !raw_descriptor(core, src, srcLevel, srcSlice, copy.descriptors, err)) ||
        (dst && !raw_descriptor(core, dst, dstLevel, dstSlice, copy.descriptors + (src ? 8 : 0), err)))
        return make_native_objc_error(4, [NSString stringWithUTF8String:err.c_str()]);

    const auto pack = [](MTLOrigin o) { return static_cast<uint32_t>(o.x | (o.y << 16)); };
    const uint32_t extent = copy.width | (copy.height << 16);
    if (src && dst) {
        copy.args[0] = pack(srcOrigin);
        copy.args[1] = pack(dstOrigin);
        copy.args[2] = extent;
    } else {
        const uint32_t bpe = [(src ?: dst) gmValidatedDesc].bpe;
        /* The meta shader computes byte offsets in 32 bits and uses aligned vector I/O. */
        const uint64_t row = size.width * bpe;
        if (!bufferVA || pitch < row || pitch > UINT32_MAX || (bufferVA % bpe) || (pitch % bpe) ||
            (size.height - 1) * pitch + row > (1ull << 32))
            return make_native_objc_error(5, @"unsupported image blit buffer alignment or span");
        copy.args[0] = static_cast<uint32_t>(bufferVA);
        copy.args[1] = static_cast<uint32_t>(bufferVA >> 32);
        copy.args[2] = pack(src ? srcOrigin : dstOrigin);
        copy.args[3] = extent;
        copy.args[4] = static_cast<uint32_t>(pitch);
        copy.args[5] = bpe;
    }

    std::lock_guard<std::mutex> lock(core.runnerMutex);
    auto &kernel = !src ? core.imageUpload : !dst ? core.imageReadback : core.imageCopy;
    if (!kernel.code_va && !compile_copy(*core.runner, src != nil, dst != nil, kernel, err))
        return make_native_objc_error(4, [NSString stringWithUTF8String:err.c_str()]);
    const auto result = core.runner->run_meta_image_copy(kernel, copy);
    if (!result.ok)
        return make_native_objc_error(4, [NSString stringWithUTF8String:result.error.c_str()]);
    return nil;
}

} // namespace gm::native::mtl
