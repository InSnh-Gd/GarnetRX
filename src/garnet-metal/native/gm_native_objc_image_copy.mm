// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#import "gm_native_objc_texture.h"
#import "gm_native_objc_objects_internal.h"
#include "gm_native_copy_pure.h"
#include "gm_native_xr10_pure.h"
#include "gm_nir_meta_compute.h"

#include <type_traits>

/* Forward-declare NativeMetal-AMD 16c5026's gm_meta_xr10_copy_key so this translation
 * unit compiles cleanly both before and after deps/deps.lock pins 16c5026:
 * - Against >= 16c5026, gm_meta_xr10_copy_key is complete and gm_meta_compile_xr10_copy is called.
 * - Against ef3ed7c, gm_meta_xr10_copy_key stays incomplete and GPU XR10 fails closed cleanly. */
struct gm_meta_xr10_copy_key;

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

template <typename T, typename = void>
struct has_meta_xr10_copy : std::false_type {};

template <typename T>
struct has_meta_xr10_copy<T, std::void_t<decltype(sizeof(T))>> : std::true_type {};

template <typename KeyT = ::gm_meta_xr10_copy_key>
auto compile_meta_xr10_copy(enum radeon_family family,
                            uint8_t format,
                            uint8_t direction,
                            uint8_t src,
                            uint8_t dst,
                            std::string &err)
    -> std::enable_if_t<has_meta_xr10_copy<KeyT>::value, gm_aco_compiled_shader> {
    (void)err;
    KeyT key;
    key.format = format;
    key.direction = direction;
    key.src = src;
    key.dst = dst;
    return gm_meta_compile_xr10_copy(family, key);
}

template <typename KeyT = ::gm_meta_xr10_copy_key>
auto compile_meta_xr10_copy(enum radeon_family,
                            uint8_t, uint8_t, uint8_t, uint8_t,
                            std::string &err)
    -> std::enable_if_t<!has_meta_xr10_copy<KeyT>::value, gm_aco_compiled_shader> {
    gm_aco_compiled_shader shader;
    err = "GPU XR10 pack/unpack kernel unavailable in pinned NativeMetal-AMD";
    shader.error = err;
    return shader;
}

/* runnerMutex is held. Caches compiled XR10 pack/unpack kernels in core.imageCopyKernels
 * under high-bit tag 0x80000000u (disjoint from regular image_copy IDs). */
const NativeCompiledKernel *xr10_copy_kernel(GarnetDeviceCore &core,
                                             uint8_t format, uint8_t direction,
                                             uint8_t src, uint8_t dst,
                                             std::string &err) {
    const uint32_t id = 0x80000000u |
                        static_cast<uint32_t>(format & 0xFu) |
                        (static_cast<uint32_t>(direction & 0xFu) << 4) |
                        (static_cast<uint32_t>(src & 0x3u) << 8) |
                        (static_cast<uint32_t>(dst & 0x3u) << 10);
    const auto found = core.imageCopyKernels.find(id);
    if (found != core.imageCopyKernels.end()) return &found->second;
    if (!core.runner || !core.runner->is_initialized() || !core.runner->radeon_info()) {
        err = "compute runner unavailable for XR10 copy";
        return nullptr;
    }
    const auto shader = compile_meta_xr10_copy(core.runner->radeon_info()->family,
                                               format, direction, src, dst, err);
    if (!shader.ok) {
        if (err.empty()) err = shader.error;
        return nullptr;
    }
    if (shader.num_user_sgprs != 2u || shader.config.scratch_bytes_per_wave || shader.config.lds_size) {
        err = "unexpected XR10 copy kernel ABI";
        return nullptr;
    }
    NativeShaderUploadDesc up;
    up.name = "xr10_copy";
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

static NSError *prepare_xr10_copy(GarnetDeviceCore &core, uint32_t mtlFormat, bool pack,
                                  const CopyEnd &src, const CopyEnd &dst,
                                  const copy::Extent &extent,
                                  NativeComputeRunner::ImageCopy &image,
                                  NativeCompiledKernel &kernel) {
    if (!gm::native::xr10::xr10_gpu_copy_enabled())
        return make_native_objc_error(1, @"GPU XR10 pack/unpack disabled by GARNET_NATIVE_GPU_XR10=0");
    const auto metaFmt = gm::native::xr10::mtl_format_to_xr10_meta_format(mtlFormat);
    if (metaFmt == gm::native::xr10::Xr10MetaFormat::Invalid)
        return make_native_objc_error(5, @"invalid XR10 pixel format");
    if (!gm::native::xr10::xr10_extent_gpu_valid(extent.width, extent.height, extent.depth))
        return make_native_objc_error(5, @"invalid XR10 copy region");

    gm_meta_image_copy_params params = {};
    params.width = extent.width;
    params.height = extent.height;
    uint8_t srcKind = GM_META_COPY_MEM;
    uint8_t dstKind = GM_META_COPY_MEM;
    std::string err;
    const auto fail = [&] { return make_native_objc_error(4, [NSString stringWithUTF8String:err.c_str()]); };

    if (src.texture) {
        uint32_t z = 0;
        if (!raw_descriptor(core, src, image.table, srcKind, z, err)) return fail();
        if (srcKind == GM_META_COPY_IMG_MSAA)
            return make_native_objc_error(5, @"XR10 pack/unpack does not support multisample textures");
        params.src_x = src.x;
        params.src_y = src.y;
        params.src_z = z;
    } else {
        if (!gm::native::xr10::xr10_mem_region_gpu_aligned(
                src.mem.va, src.mem.row_pitch, src.mem.slice_pitch, extent.height, extent.depth))
            return make_native_objc_error(5, @"XR10 copy source memory must be 4-byte aligned");
        params.src_va = src.mem.va;
        params.src_row_pitch = static_cast<uint32_t>(src.mem.row_pitch);
        params.src_slice_pitch = src.mem.slice_pitch;
    }
    if (dst.texture) {
        uint32_t z = 0;
        if (!raw_descriptor(core, dst, image.table + 8, dstKind, z, err)) return fail();
        if (dstKind == GM_META_COPY_IMG_MSAA)
            return make_native_objc_error(5, @"XR10 pack/unpack does not support multisample textures");
        params.dst_x = dst.x;
        params.dst_y = dst.y;
        params.dst_z = z;
    } else {
        if (!gm::native::xr10::xr10_mem_region_gpu_aligned(
                dst.mem.va, dst.mem.row_pitch, dst.mem.slice_pitch, extent.height, extent.depth))
            return make_native_objc_error(5, @"XR10 copy destination memory must be 4-byte aligned");
        params.dst_va = dst.mem.va;
        params.dst_row_pitch = static_cast<uint32_t>(dst.mem.row_pitch);
        params.dst_slice_pitch = dst.mem.slice_pitch;
    }

    static_assert(GM_META_IMAGE_COPY_PARAMS_OFFSET + sizeof(params) <= sizeof(image.table), "xr10 copy table");
    std::memcpy(image.table + GM_META_IMAGE_COPY_PARAMS_OFFSET / 4, &params, sizeof(params));
    image.groups[0] = (extent.width + 7u) / 8u;
    image.groups[1] = (extent.height + 7u) / 8u;
    image.groups[2] = extent.depth;

    const uint8_t dir = static_cast<uint8_t>(
        pack ? gm::native::xr10::Xr10MetaDir::PackFromRgba16f
             : gm::native::xr10::Xr10MetaDir::UnpackToRgba16f);
    std::lock_guard<std::mutex> lock(core.runnerMutex);
    const NativeCompiledKernel *found =
        xr10_copy_kernel(core, static_cast<uint8_t>(metaFmt), dir, srcKind, dstKind, err);
    if (!found) return fail();
    kernel = *found;
    return nil;
}

NSError *submit_xr10_copy(GarnetDeviceCore &core, uint32_t mtlFormat, bool pack,
                          const CopyEnd &src, const CopyEnd &dst,
                          const copy::Extent &extent) {
    NativeComputeRunner::ImageCopy image;
    NativeCompiledKernel kernel;
    if (NSError *failure = prepare_xr10_copy(core, mtlFormat, pack, src, dst, extent, image, kernel))
        return failure;
    std::lock_guard<std::mutex> lock(core.runnerMutex);
    const auto result = core.runner->run_meta_image_copy(kernel, image);
    if (!result.ok)
        return make_native_objc_error(4, [NSString stringWithUTF8String:result.error.c_str()]);
    return nil;
}

NSError *append_xr10_copy_dispatch(GarnetNativeCommandBuffer *cmd, uint32_t mtlFormat, bool pack,
                                   const CopyEnd &src, const CopyEnd &dst,
                                   const copy::Extent &extent, GarnetNativeTexture *written,
                                   const std::vector<id> &used,
                                   const gm_native_bo_access_t * _Nullable bufAccess) {
    auto core = [cmd gmCore];
    NativeComputeRunner::ImageCopy image;
    ComputeDispatchItem item;
    if (NSError *failure =
            prepare_xr10_copy(*core, mtlFormat, pack, src, dst, extent, image, item.prebuiltKernel))
        return failure;
    NSError *error = nil;
    if (![cmd gmAllocateTransientBytes:image.table length:sizeof(image.table) outGpuVA:item.imageTableVA
                                 error:&error])
        return error ?: make_native_objc_error(4, @"XR10 copy table allocation failed");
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

void retire_xr10_ios_host_cache(GarnetDeviceCore &core, Xr10IosHostCache &cache,
                                IOSurfaceRef _Nullable surf) {
    gm::native::NativeBuffer bo{};
    {
        std::lock_guard<std::mutex> lock(cache.mu);
        bo = cache.bo;
        cache.bo = {};
        cache.surf_base = 0u;
        cache.alloc_size = 0u;
        cache.import_tried = false;
    }
    if (bo.gpu_va != 0ull || bo.bo_opaque || bo.kms_handle != 0u) {
        std::function<void()> onRetire;
        if (surf) {
            CFRetain(surf);
            onRetire = [surf]() { CFRelease(surf); };
        }
        retire_or_defer_buffer(core, bo, std::move(onRetire));
    }
}

static bool try_xr10_gpu_buffer_sync(GarnetDeviceCore &core, uint32_t mtlFormat, bool pack,
                                     uint32_t width, uint32_t height,
                                     uint64_t packedGpuVA, uint64_t packedRowPitch,
                                     uint64_t fp16GpuVA, uint64_t fp16RowPitch,
                                     bool hasCpuMapping, NSError * _Nullable * _Nullable outError) {
    if (outError) *outError = nil;
    if (packedGpuVA == 0ull || fp16GpuVA == 0ull) return false;
    const uint64_t packedSlice = packedRowPitch * static_cast<uint64_t>(height);
    const uint64_t fp16Slice = fp16RowPitch * static_cast<uint64_t>(height);
    if (!gm::native::xr10::xr10_sync_should_use_gpu(
            mtlFormat, width, height, 1u, hasCpuMapping, true,
            packedGpuVA, packedRowPitch, packedSlice,
            fp16GpuVA, fp16RowPitch, fp16Slice,
            gm::native::xr10::xr10_gpu_copy_enabled())) {
        return false;
    }
    CopyEnd packedEnd, fp16End;
    packedEnd.mem = {packedGpuVA, packedRowPitch, packedSlice};
    fp16End.mem = {fp16GpuVA, fp16RowPitch, fp16Slice};
    if (!pack && hasCpuMapping) __atomic_thread_fence(__ATOMIC_RELEASE);
    NSError *err = submit_xr10_copy(core, mtlFormat, pack,
                                    pack ? fp16End : packedEnd,
                                    pack ? packedEnd : fp16End,
                                    {width, height, 1u});
    if (err) {
        if (outError) *outError = err;
        return false;
    }
    core.gl2ExternalDirtyGen.fetch_add(1ull, std::memory_order_release);
    if (pack && hasCpuMapping) __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return true;
}

bool sync_buffer_shadow_from_parent(GarnetDeviceCore &core, const ValidatedTexDesc &desc,
                                    uint64_t parentGpuVA, const void * _Nullable parentCpu,
                                    uint64_t parentBpr, bool managedDual,
                                    uint64_t shadowGpuVA, void * _Nullable shadowCpu,
                                    uint64_t shadowBpr, NSError * _Nullable * _Nullable outError) {
    const bool xr10 = gm::native::xr10::is_xr10_mtl_format(desc.pixel_format);
    if (xr10 && !managedDual &&
        try_xr10_gpu_buffer_sync(core, desc.pixel_format, false, desc.width, desc.height,
                                 parentGpuVA, parentBpr, shadowGpuVA, shadowBpr,
                                 parentCpu != nullptr, outError)) {
        return true;
    }
    if (!parentCpu || !shadowCpu) return false;
    const auto *srcBase = static_cast<const uint8_t *>(parentCpu);
    auto *dstBase = static_cast<uint8_t *>(shadowCpu);
    for (uint64_t y = 0; y < desc.height; ++y) {
        const uint8_t *src = srcBase + y * parentBpr;
        uint8_t *dst = dstBase + y * shadowBpr;
        if (xr10) gm::native::xr10::transcode_xr10_row_to_rgba16f(desc.pixel_format, src, dst, desc.width);
        else std::memcpy(dst, src, static_cast<size_t>(static_cast<uint64_t>(desc.width) * desc.bpe));
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return true;
}

void sync_buffer_shadow_to_parent(GarnetDeviceCore &core, const ValidatedTexDesc &desc,
                                  uint64_t shadowGpuVA, const void * _Nullable shadowCpu,
                                  uint64_t shadowBpr, uint64_t parentGpuVA,
                                  void * _Nullable parentCpu, uint64_t parentBpr,
                                  bool managedDual) {
    const bool xr10 = gm::native::xr10::is_xr10_mtl_format(desc.pixel_format);
    if (xr10 && !managedDual &&
        try_xr10_gpu_buffer_sync(core, desc.pixel_format, true, desc.width, desc.height,
                                 parentGpuVA, parentBpr, shadowGpuVA, shadowBpr,
                                 parentCpu != nullptr, nullptr)) {
        return;
    }
    if (!parentCpu || !shadowCpu) return;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const auto *srcBase = static_cast<const uint8_t *>(shadowCpu);
    auto *dstBase = static_cast<uint8_t *>(parentCpu);
    for (uint64_t y = 0; y < desc.height; ++y) {
        const uint8_t *src = srcBase + y * shadowBpr;
        uint8_t *dst = dstBase + y * parentBpr;
        if (xr10) gm::native::xr10::transcode_rgba16f_row_to_xr10(desc.pixel_format, src, dst, desc.width);
        else std::memcpy(dst, src, static_cast<size_t>(static_cast<uint64_t>(desc.width) * desc.bpe));
    }
}

static bool try_xr10_gpu_iosurface_sync(GarnetDeviceCore &core, Xr10IosHostCache &cache,
                                        uint32_t mtlFormat, bool pack, uint32_t width, uint32_t height,
                                        uintptr_t surfBase, size_t allocSize, size_t planeOff,
                                        uint32_t iosBytesPerRow, uint64_t fp16GpuVA, uint32_t fp16RowPitch) {
    const uint64_t pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (fp16GpuVA == 0ull || !gm::native::xr10::xr10_gpu_copy_enabled() ||
        pixels < gm::native::xr10::kXr10GpuTranscodeMinPixels ||
        !gm::native::xr10::xr10_extent_gpu_valid(width, height, 1u) ||
        (iosBytesPerRow & 3u) != 0u || (planeOff & 3u) != 0u || (fp16RowPitch & 3u) != 0u) {
        return false;
    }
    uint64_t hostGpuVA = 0ull;
    bool hostReadOnly = true;
    bool needImport = false;
    gm::native::NativeBuffer staleBo{};
    {
        std::lock_guard<std::mutex> lock(cache.mu);
        if (cache.bo.gpu_va != 0ull && cache.surf_base == surfBase && cache.alloc_size == allocSize) {
            hostGpuVA = cache.bo.gpu_va;
            hostReadOnly = cache.bo.is_read_only;
        } else if (!cache.import_tried || cache.bo.gpu_va != 0ull) {
            staleBo = cache.bo;
            cache.bo = {};
            cache.import_tried = true;
            cache.surf_base = surfBase;
            cache.alloc_size = allocSize;
            needImport = true;
        }
    }
    if (staleBo.gpu_va != 0ull || staleBo.bo_opaque || staleBo.kms_handle != 0u) {
        retire_or_defer_buffer(core, staleBo);
        staleBo = {};
    }
    if (needImport) {
        gm::native::HostVmRangeProps vmProps{};
        std::string herr;
        gm::native::NativeBuffer impBo{};
        bool impOk = false;
        {
            std::lock_guard<std::mutex> runLock(core.runnerMutex);
            if (core.runner && core.runner->is_initialized()) {
                impOk = probe_host_range_props(reinterpret_cast<void *>(surfBase), allocSize, vmProps, herr) &&
                        core.runner->import_host_buffer(
                            reinterpret_cast<void *>(surfBase), allocSize, vmProps.any_read_only, impBo, herr);
            }
        }
        if (impOk && impBo.gpu_va != 0ull) {
            std::lock_guard<std::mutex> lock(cache.mu);
            if (cache.surf_base == surfBase && cache.alloc_size == allocSize && cache.bo.gpu_va == 0ull) {
                cache.bo = impBo;
                hostGpuVA = impBo.gpu_va;
                hostReadOnly = impBo.is_read_only;
            } else {
                staleBo = impBo;
            }
        }
        if (staleBo.gpu_va != 0ull || staleBo.bo_opaque || staleBo.kms_handle != 0u) {
            retire_or_defer_buffer(core, staleBo);
        }
    }
    if (hostGpuVA == 0ull || (pack && hostReadOnly)) return false;
    return try_xr10_gpu_buffer_sync(core, mtlFormat, pack, width, height,
                                    hostGpuVA + static_cast<uint64_t>(planeOff), iosBytesPerRow,
                                    fp16GpuVA, fp16RowPitch, true, nullptr);
}

void sync_xr10_iosurface_rows(GarnetDeviceCore * _Nullable core, Xr10IosHostCache &cache,
                              const ValidatedTexDesc &desc, bool pack,
                              uintptr_t surfBase, size_t allocSize, size_t planeOff,
                              uint32_t iosBytesPerRow, void *iosPlaneCpu,
                              uint64_t fp16GpuVA, void *fp16Cpu, uint32_t fp16Pitch) {
    if (core && try_xr10_gpu_iosurface_sync(
                    *core, cache, desc.pixel_format, pack, desc.width, desc.height,
                    surfBase, allocSize, planeOff, iosBytesPerRow, fp16GpuVA, fp16Pitch)) {
        return;
    }
    if (!pack) {
        const auto *src = static_cast<const uint8_t *>(iosPlaneCpu);
        auto *dst = static_cast<uint8_t *>(fp16Cpu);
        for (uint32_t y = 0u; y < desc.height; ++y) {
            gm::native::xr10::transcode_xr10_row_to_rgba16f(
                desc.pixel_format, src + static_cast<uint64_t>(y) * iosBytesPerRow,
                dst + static_cast<uint64_t>(y) * fp16Pitch, desc.width);
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
    } else {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const auto *src = static_cast<const uint8_t *>(fp16Cpu);
        auto *dst = static_cast<uint8_t *>(iosPlaneCpu);
        for (uint32_t y = 0u; y < desc.height; ++y) {
            gm::native::xr10::transcode_rgba16f_row_to_xr10(
                desc.pixel_format, src + static_cast<uint64_t>(y) * fp16Pitch,
                dst + static_cast<uint64_t>(y) * iosBytesPerRow, desc.width);
        }
    }
}

} // namespace gm::native::mtl
