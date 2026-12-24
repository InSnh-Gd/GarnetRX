// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

/* The depth block's view of the depth and stencil attachments of a pass. They may be one texture
 * or two: the block takes separate base addresses, but derives both layouts from one size, level
 * count, level and sample count. */

#import "gm_native_objc_render_internal.h"
#import "gm_native_objc_texture.h"

#include "gm_native_mtl_gfx_state.h"

#include <algorithm>

namespace gm::native::render_detail {

uint32_t texture_total_slices(GarnetNativeTexture *tex) {
    if (!tex) return 0u;
    const uint64_t arr = tex.arrayLength ? static_cast<uint64_t>(tex.arrayLength) : 1ull;
    const MTLTextureType tt = tex.textureType;
    const bool isCube = (tt == MTLTextureTypeCube || tt == MTLTextureTypeCubeArray);
    const uint64_t total = isCube ? (arr * 6ull) : arr;
    return static_cast<uint32_t>(std::min<uint64_t>(total, 0x3FFFu));
}

bool depth_stencil_share_layout(GarnetNativeTexture *depth, uint32_t depthLevel,
                                GarnetNativeTexture *stencil, uint32_t stencilLevel) {
    if (!depth || !stencil) return true;
    GarnetNativeTexture *d = [depth gmRootTexture], *s = [stencil gmRootTexture];
    return d.width == s.width && d.height == s.height && d.mipmapLevelCount == s.mipmapLevelCount &&
           d.sampleCount == s.sampleCount &&
           [depth gmRootLevel] + depthLevel == [stencil gmRootLevel] + stencilLevel;
}

gm_native_gfx_depth_target_t build_depth_target(const DepthStencilBinding &b) {
    gm_native_gfx_depth_target_t zt = {};
    GarnetNativeTexture *dt = b.depth ? b.depth : b.stencil;
    if (!dt) return zt;
    const auto dfmt = gm::native::mtl::mtl_format_to_gfx_format(static_cast<uint32_t>(dt.pixelFormat));
    if (dfmt == GM_NATIVE_FMT_INVALID) return zt;
    const auto &sl = [dt gmSurfaceLayout];
    GarnetNativeTexture *root = [dt gmRootTexture];
    zt.format = dfmt;
    if (dfmt == GM_NATIVE_FMT_STENCIL8) {
        zt.stencil_gpu_va = [root gmBaseGpuVA];
    } else {
        zt.z_gpu_va = [root gmBaseGpuVA];
        if (dfmt == GM_NATIVE_FMT_DEPTH32F_S8) zt.stencil_gpu_va = [root gmBaseGpuVA] + sl.stencil_offset;
    }
    const uint32_t level = b.depth ? b.depthLevel : b.stencilLevel;
    zt.width = static_cast<uint32_t>(root.width);
    zt.height = static_cast<uint32_t>(root.height);
    zt.mip_level = static_cast<uint32_t>([dt gmRootLevel]) + level;
    zt.max_mip = static_cast<uint32_t>(root.mipmapLevelCount - 1);
    zt.sample_count = b.sampleCount;
    const uint32_t totalSlices = texture_total_slices(dt);
    const uint32_t rootSlice = static_cast<uint32_t>([dt gmRootSlice]);
    zt.slice_start = rootSlice + (b.depth ? b.depthSlice : b.stencilSlice);
    zt.slice_max = (b.layered && totalSlices > 0u) ? (rootSlice + totalSlices - 1u) : zt.slice_start;
    zt.z_swizzle_mode = sl.valid ? sl.swizzle_mode : 3u;
    zt.s_swizzle_mode = (sl.valid && sl.has_stencil) ? sl.stencil_swizzle_mode : zt.z_swizzle_mode;

    if (b.depth && b.stencil) {
        /* The stencil plane of its own texture. One slice number serves both planes, so a different
         * stencil slice moves the stencil base instead. */
        GarnetNativeTexture *stencilRoot = [b.stencil gmRootTexture];
        const auto &ssl = [b.stencil gmSurfaceLayout];
        const uint32_t all = std::max(1u, texture_total_slices(stencilRoot));
        const uint32_t slice = static_cast<uint32_t>([b.stencil gmRootSlice]) + b.stencilSlice;
        const int64_t shift = (static_cast<int64_t>(slice) - static_cast<int64_t>(zt.slice_start)) *
                              static_cast<int64_t>(ssl.stencil_size / all);
        zt.stencil_gpu_va = [stencilRoot gmBaseGpuVA] + ssl.stencil_offset + shift;
        zt.s_swizzle_mode = ssl.stencil_swizzle_mode;
        if (b.layered && totalSlices > 0u && slice < all)
            zt.slice_max = std::min(zt.slice_max, zt.slice_start + (all - slice) - 1u);
    }

    /* The HiZ surface describes level 0 only. */
    const bool useHiZ = b.hizAllowed && zt.mip_level == 0u && sl.valid && sl.has_hiz && [dt gmHasHiZ] &&
                        ([dt gmHiZMetadataVA] != 0ull) && (dfmt != GM_NATIVE_FMT_STENCIL8);
    zt.hiz_enabled = useHiZ;
    if (useHiZ) {
        zt.hiz_gpu_va = [dt gmHiZGpuVA];
        zt.hiz_metadata_va = [dt gmHiZMetadataVA];
        zt.hiz_width_in_tiles = sl.hiz_width_in_tiles;
        zt.hiz_height_in_tiles = sl.hiz_height_in_tiles;
        zt.hiz_swizzle_mode = sl.hiz_swizzle_mode;
    }
    /* GFX12 HiZ is a separate surface from Z; keep inline Z/S compress disabled
     * so depth-sampling textures read clean uncompressed Z values directly. */
    zt.z_compress_disable = true;
    zt.s_compress_disable = true;
    return zt;
}

} // namespace gm::native::render_detail
