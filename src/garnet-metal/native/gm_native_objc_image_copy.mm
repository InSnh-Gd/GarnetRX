// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#import "gm_native_objc_texture.h"
#import "gm_native_objc_objects_internal.h"
#include "gm_native_copy_pure.h"
#include "gm_nir_meta_compute.h"

namespace gm::native::mtl {

namespace {

/* The raw UINT view of one level of the surface holding `end`, and where the copy starts in it. */
bool raw_descriptor(GarnetDeviceCore &core, const CopyEnd &end, uint32_t *out, uint8_t &kind,
                    uint32_t &z, std::string &err) {
    GarnetNativeTexture *tex = end.texture;
    const auto &layout = [tex gmSurfaceLayout];
    const auto &td = [tex gmValidatedDesc];
    const NSUInteger level = end.level + [tex gmRootLevel];
    const NSUInteger slice = end.slice + [tex gmRootSlice];
    const bool volume = layout.desc.texture_type == TextureType::Tex3D;
    const uint32_t layers = [[tex gmRootTexture] gmValidatedDesc].effective_slices;
    if (!layout.valid || level >= layout.desc.mipmap_levels || (!volume && slice >= layers)) {
        err = "image copy subresource out of range";
        return false;
    }
    NativeTextureViewDesc view;
    view.view_format = static_cast<PixelFormat>(hybrid::raw_view_format_for_bpp(td.bpe));
    if (view.view_format == PixelFormat::Invalid) {
        err = "unsupported raw image element size";
        return false;
    }
    if (volume) {
        kind = GM_META_COPY_IMG_3D;
        view.view_type = TextureType::Tex3D;
        z = end.z;
    } else {
        kind = layout.desc.sample_count > 1u ? GM_META_COPY_IMG_MSAA : GM_META_COPY_IMG_2D_ARRAY;
        view.view_type = layout.desc.sample_count > 1u ? TextureType::Tex2DMultisampleArray
                                                       : TextureType::Tex2DArray;
        view.first_layer = static_cast<uint32_t>(slice);
        view.layer_count = 1u;
        z = 0u;
    }
    view.first_level = static_cast<uint32_t>(level);
    view.level_count = 1u;
    view.allow_dcc = layout.gfx12_dcc_enabled;
    return core.surfaceCtx.build_image_descriptor(layout, [[tex gmRootTexture] gmBaseGpuVA], view, out, err);
}

/* runnerMutex is held. */
const NativeCompiledKernel *copy_kernel(GarnetDeviceCore &core, const gm_meta_image_copy_key &key,
                                        std::string &err) {
    const uint32_t id = key.src | (key.dst << 2) | (key.bpe << 4) | (key.src_bytes << 9) |
                        (key.dst_bytes << 10);
    const auto found = core.imageCopyKernels.find(id);
    if (found != core.imageCopyKernels.end()) return &found->second;
    const auto shader = gm_meta_compile_image_copy(core.runner->radeon_info()->family, key);
    if (!shader.ok) {
        err = shader.error;
        return nullptr;
    }
    if (shader.num_user_sgprs != 2u || shader.config.scratch_bytes_per_wave || shader.config.lds_size) {
        err = "unexpected image copy kernel ABI";
        return nullptr;
    }
    NativeShaderUploadDesc up;
    up.name = "image_copy";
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
    NativeCompiledKernel kernel;
    if (!core.runner->upload_compiled_shader(up, kernel, err)) return nullptr;
    return &core.imageCopyKernels.emplace(id, kernel).first->second;
}

} // namespace

static NSError *prepare_image_copy(GarnetDeviceCore &core, const CopyEnd &src, const CopyEnd &dst,
                                   const copy::Extent &extent, uint32_t bpe,
                                   NativeComputeRunner::ImageCopy &image, NativeCompiledKernel &kernel) {
    if (!extent.width || !extent.height || !extent.depth ||
        extent.width > UINT16_MAX || extent.height > UINT16_MAX || extent.depth > UINT16_MAX)
        return make_native_objc_error(5, @"invalid image copy region");

    gm_meta_image_copy_key key;
    gm_meta_image_copy_params params = {};
    key.bpe = static_cast<uint8_t>(bpe);
    params.width = extent.width;
    params.height = extent.height;
    std::string err;
    const auto fail = [&] { return make_native_objc_error(4, [NSString stringWithUTF8String:err.c_str()]); };

    if (src.texture) {
        uint32_t z = 0;
        if (!raw_descriptor(core, src, image.table, key.src, z, err)) return fail();
        params.src_x = src.x;
        params.src_y = src.y;
        params.src_z = z;
    } else {
        key.src = GM_META_COPY_MEM;
        key.src_bytes = copy::needs_byte_access(src.mem, bpe, extent);
        params.src_va = src.mem.va;
        params.src_row_pitch = static_cast<uint32_t>(src.mem.row_pitch);
        params.src_slice_pitch = src.mem.slice_pitch;
    }
    if (dst.texture) {
        uint32_t z = 0;
        if (!raw_descriptor(core, dst, image.table + 8, key.dst, z, err)) return fail();
        params.dst_x = dst.x;
        params.dst_y = dst.y;
        params.dst_z = z;
    } else {
        key.dst = GM_META_COPY_MEM;
        key.dst_bytes = copy::needs_byte_access(dst.mem, bpe, extent);
        params.dst_va = dst.mem.va;
        params.dst_row_pitch = static_cast<uint32_t>(dst.mem.row_pitch);
        params.dst_slice_pitch = dst.mem.slice_pitch;
    }
    if ((!src.texture && (!src.mem.va || src.mem.row_pitch > UINT32_MAX)) ||
        (!dst.texture && (!dst.mem.va || dst.mem.row_pitch > UINT32_MAX)))
        return make_native_objc_error(5, @"invalid image copy memory region");

    static_assert(GM_META_IMAGE_COPY_PARAMS_OFFSET + sizeof(params) <= sizeof(image.table), "copy table");
    std::memcpy(image.table + GM_META_IMAGE_COPY_PARAMS_OFFSET / 4, &params, sizeof(params));
    const bool msaa = key.src == GM_META_COPY_IMG_MSAA;
    if (msaa != (key.dst == GM_META_COPY_IMG_MSAA))
        return make_native_objc_error(5, @"multisample textures copy only to multisample textures");
    image.groups[0] = (extent.width + 7u) / 8u;
    image.groups[1] = (extent.height + 7u) / 8u;
    image.groups[2] = msaa ? [(src.texture) gmValidatedDesc].sample_count : extent.depth;

    std::lock_guard<std::mutex> lock(core.runnerMutex);
    const NativeCompiledKernel *found = copy_kernel(core, key, err);
    if (!found) return fail();
    kernel = *found;
    return nil;
}

NSError *submit_image_copy(GarnetDeviceCore &core, const CopyEnd &src, const CopyEnd &dst,
                           const copy::Extent &extent, uint32_t bpe) {
    NativeComputeRunner::ImageCopy image;
    NativeCompiledKernel kernel;
    if (NSError *failure = prepare_image_copy(core, src, dst, extent, bpe, image, kernel)) return failure;
    std::lock_guard<std::mutex> lock(core.runnerMutex);
    const auto result = core.runner->run_meta_image_copy(kernel, image);
    if (!result.ok)
        return make_native_objc_error(4, [NSString stringWithUTF8String:result.error.c_str()]);
    return nil;
}

NSError *append_image_copy_dispatch(GarnetNativeCommandBuffer *cmd, const CopyEnd &src, const CopyEnd &dst,
                                    const copy::Extent &extent, uint32_t bpe, GarnetNativeTexture *written,
                                    const std::vector<id> &used,
                                    const gm_native_bo_access_t * _Nullable bufAccess) {
    auto core = [cmd gmCore];
    NativeComputeRunner::ImageCopy image;
    ComputeDispatchItem item;
    if (NSError *failure = prepare_image_copy(*core, src, dst, extent, bpe, image, item.prebuiltKernel))
        return failure;
    NSError *error = nil;
    if (![cmd gmAllocateTransientBytes:image.table length:sizeof(image.table) outGpuVA:item.imageTableVA
                                 error:&error])
        return error ?: make_native_objc_error(4, @"image copy table allocation failed");
    item.hasPrebuiltKernel = true;
    item.local[0] = item.local[1] = 8u;
    std::copy(std::begin(image.groups), std::end(image.groups), item.groups);
    for (id object : used) {
        if ([object isKindOfClass:GarnetNativeTexture.class]) {
            item.textures.push_back(object);
            item.textureWritten.push_back(object == written ? 1u : 0u);
        } else if ([object isKindOfClass:GarnetNativeBuffer.class]) {
            item.retainedBuffers.push_back(object);
        }
    }
    if (written) item.writtenTextures.push_back(written);
    if (bufAccess && bufAccess->bo_id != 0ull && bufAccess->size > 0ull) {
        item.bufferRanges.push_back(*bufAccess);
        item.exactWriteRanges = true;
    }
    [cmd gmAppendComputeDispatch:std::move(item)];
    return nil;
}

} // namespace gm::native::mtl
