/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_sparse_prt.cpp - Pure-native GFX12 (RDNA 4) Sparse PRT tile
 * geometry / mip-tail calculator, atomic MTLHeap physical page-table manager,
 * AMDGPU_VA_OP_{MAP,REPLACE,CLEAR} + AMDGPU_VM_PAGE_PRT batch emitter, and
 * GL2/UTCL2 VM-invalidation hazard barrier emitters.
 */
#include "gm_native_sparse_prt.h"

#include <algorithm>
#include <cstring>

namespace gm::native {

namespace {

SparsePrtStatus fail_sp(SparsePrtStatus st, const char *msg, std::string *out_error) {
    if (out_error)
        *out_error = msg ? msg : sparse_prt_status_name(st);
    return st;
}

struct SparseFormatDesc {
    PixelFormat fmt;
    uint8_t     bpe;
    uint8_t     blk_w;
    uint8_t     blk_h;
    bool        is_bc;
};

const SparseFormatDesc *lookup_sparse_format(PixelFormat fmt) {
    static constexpr SparseFormatDesc kTable[] = {
        /* 1 BPE uncompressed */
        {PixelFormat::A8Unorm,          1u, 1u, 1u, false},
        {PixelFormat::R8Unorm,          1u, 1u, 1u, false},
        {PixelFormat::R8Unorm_sRGB,     1u, 1u, 1u, false},
        {PixelFormat::R8Snorm,          1u, 1u, 1u, false},
        {PixelFormat::R8Uint,           1u, 1u, 1u, false},
        {PixelFormat::R8Sint,           1u, 1u, 1u, false},
        {PixelFormat::Stencil8,         1u, 1u, 1u, false},
        /* 2 BPE uncompressed */
        {PixelFormat::R16Unorm,         2u, 1u, 1u, false},
        {PixelFormat::R16Snorm,         2u, 1u, 1u, false},
        {PixelFormat::R16Uint,          2u, 1u, 1u, false},
        {PixelFormat::R16Sint,          2u, 1u, 1u, false},
        {PixelFormat::R16Float,         2u, 1u, 1u, false},
        {PixelFormat::RG8Unorm,         2u, 1u, 1u, false},
        {PixelFormat::RG8Unorm_sRGB,    2u, 1u, 1u, false},
        {PixelFormat::RG8Snorm,         2u, 1u, 1u, false},
        {PixelFormat::RG8Uint,          2u, 1u, 1u, false},
        {PixelFormat::RG8Sint,          2u, 1u, 1u, false},
        {PixelFormat::Depth16Unorm,     2u, 1u, 1u, false},
        /* 4 BPE uncompressed */
        {PixelFormat::R32Uint,          4u, 1u, 1u, false},
        {PixelFormat::R32Sint,          4u, 1u, 1u, false},
        {PixelFormat::R32Float,         4u, 1u, 1u, false},
        {PixelFormat::RG16Unorm,        4u, 1u, 1u, false},
        {PixelFormat::RG16Snorm,        4u, 1u, 1u, false},
        {PixelFormat::RG16Uint,         4u, 1u, 1u, false},
        {PixelFormat::RG16Sint,         4u, 1u, 1u, false},
        {PixelFormat::RG16Float,        4u, 1u, 1u, false},
        {PixelFormat::RGBA8Unorm,       4u, 1u, 1u, false},
        {PixelFormat::RGBA8Unorm_sRGB,  4u, 1u, 1u, false},
        {PixelFormat::RGBA8Snorm,       4u, 1u, 1u, false},
        {PixelFormat::RGBA8Uint,        4u, 1u, 1u, false},
        {PixelFormat::RGBA8Sint,        4u, 1u, 1u, false},
        {PixelFormat::BGRA8Unorm,       4u, 1u, 1u, false},
        {PixelFormat::BGRA8Unorm_sRGB,  4u, 1u, 1u, false},
        {PixelFormat::RGB10A2Unorm,     4u, 1u, 1u, false},
        {PixelFormat::RGB10A2Uint,      4u, 1u, 1u, false},
        {PixelFormat::RG11B10Float,     4u, 1u, 1u, false},
        {PixelFormat::RGB9E5Float,      4u, 1u, 1u, false},
        {PixelFormat::BGR10A2Unorm,     4u, 1u, 1u, false},
        {PixelFormat::Depth32Float,     4u, 1u, 1u, false},
        /* 8 BPE uncompressed */
        {PixelFormat::RG32Uint,         8u, 1u, 1u, false},
        {PixelFormat::RG32Sint,         8u, 1u, 1u, false},
        {PixelFormat::RG32Float,        8u, 1u, 1u, false},
        {PixelFormat::RGBA16Unorm,      8u, 1u, 1u, false},
        {PixelFormat::RGBA16Snorm,      8u, 1u, 1u, false},
        {PixelFormat::RGBA16Uint,       8u, 1u, 1u, false},
        {PixelFormat::RGBA16Sint,       8u, 1u, 1u, false},
        {PixelFormat::RGBA16Float,      8u, 1u, 1u, false},
        {PixelFormat::BGRA10_XR,        8u, 1u, 1u, false},
        {PixelFormat::BGRA10_XR_sRGB,   8u, 1u, 1u, false},
        {PixelFormat::BGR10_XR,         8u, 1u, 1u, false},
        {PixelFormat::BGR10_XR_sRGB,    8u, 1u, 1u, false},
        /* 16 BPE uncompressed */
        {PixelFormat::RGBA32Uint,      16u, 1u, 1u, false},
        {PixelFormat::RGBA32Sint,      16u, 1u, 1u, false},
        {PixelFormat::RGBA32Float,     16u, 1u, 1u, false},
        /* BC 4x4 block-compressed (8 B/block) */
        {PixelFormat::BC1_RGBA,         8u, 4u, 4u, true},
        {PixelFormat::BC1_RGBA_sRGB,    8u, 4u, 4u, true},
        {PixelFormat::BC4_RUnorm,       8u, 4u, 4u, true},
        {PixelFormat::BC4_RSnorm,       8u, 4u, 4u, true},
        /* BC 4x4 block-compressed (16 B/block) */
        {PixelFormat::BC2_RGBA,        16u, 4u, 4u, true},
        {PixelFormat::BC2_RGBA_sRGB,   16u, 4u, 4u, true},
        {PixelFormat::BC3_RGBA,        16u, 4u, 4u, true},
        {PixelFormat::BC3_RGBA_sRGB,   16u, 4u, 4u, true},
        {PixelFormat::BC5_RGUnorm,     16u, 4u, 4u, true},
        {PixelFormat::BC5_RGSnorm,     16u, 4u, 4u, true},
        {PixelFormat::BC6H_RGBFloat,   16u, 4u, 4u, true},
        {PixelFormat::BC6H_RGBUfloat,  16u, 4u, 4u, true},
        {PixelFormat::BC7_RGBAUnorm,   16u, 4u, 4u, true},
        {PixelFormat::BC7_RGBAUnorm_sRGB, 16u, 4u, 4u, true},
    };
    for (const auto &entry : kTable) {
        if (entry.fmt == fmt)
            return &entry;
    }
    return nullptr;
}

uint32_t max_mip_count_for(uint32_t w, uint32_t h, uint32_t d) {
    uint32_t m = std::max(w, std::max(h, d));
    uint32_t levels = 1u;
    while (m > 1u) {
        m >>= 1u;
        ++levels;
    }
    return levels;
}

bool compute_tile_shape(TextureType tex_type,
                        const SparseFormatDesc &f,
                        SparsePageSize page_size,
                        uint32_t sample_count,
                        uint32_t &out_w,
                        uint32_t &out_h,
                        uint32_t &out_d) {
    const bool is_3d = (tex_type == TextureType::Tex3D);
    const bool is_16k = (page_size == SparsePageSize::Size16KiB);
    const uint32_t expected_bytes = is_16k ? kSparsePageSize16KiB : kSparsePageSize64KiB;

    if (is_3d) {
        if (sample_count != 1u || f.is_bc)
            return false;
        /* Standard GFX12 SW_64KB_3D block shapes (and 16 KiB sub-tile equivalents). */
        switch (f.bpe) {
        case 1u:  out_w = 64u; out_h = 32u; out_d = 32u; break;
        case 2u:  out_w = 32u; out_h = 32u; out_d = 32u; break;
        case 4u:  out_w = 32u; out_h = 32u; out_d = 16u; break;
        case 8u:  out_w = 32u; out_h = 16u; out_d = 16u; break;
        case 16u: out_w = 16u; out_h = 16u; out_d = 16u; break;
        default: return false;
        }
        if (is_16k) {
            /* Exact 1/4 volume for 16 KiB tile. */
            out_w >>= 1u;
            out_d >>= 1u;
        }
    } else {
        /* 2D / 2DArray / Cube / CubeArray / 2DMS (SW_64KB_2D). */
        if (f.is_bc) {
            if (sample_count != 1u)
                return false;
            if (f.bpe == 8u) {
                out_w = 512u; out_h = 256u; out_d = 1u; /* 128x64 blocks * 8B = 64 KiB */
            } else if (f.bpe == 16u) {
                out_w = 256u; out_h = 256u; out_d = 1u; /* 64x64 blocks * 16B = 64 KiB */
            } else {
                return false;
            }
            if (is_16k) {
                out_w >>= 1u;
                out_h >>= 1u;
            }
        } else {
            /* The block of an N sample texel is that of a texel N times as large: each
             * doubling halves the height and the width in turn. */
            uint32_t log2_bytes = 0;
            while ((1u << log2_bytes) < f.bpe * sample_count) ++log2_bytes;
            if ((f.bpe & (f.bpe - 1u)) != 0u || f.bpe > 16u || (sample_count & (sample_count - 1u)) != 0u ||
                sample_count > 8u)
                return false;
            out_w = 256u >> (log2_bytes / 2u);
            out_h = 256u >> ((log2_bytes + 1u) / 2u);
            out_d = 1u;
            if (is_16k) {
                out_w >>= 1u;
                out_h >>= 1u;
            }
        }
    }

    if (out_w == 0u || out_h == 0u || out_d == 0u)
        return false;
    const uint64_t blocks_x = out_w / f.blk_w;
    const uint64_t blocks_y = out_h / f.blk_h;
    const uint64_t bytes = blocks_x * blocks_y * static_cast<uint64_t>(out_d) *
                           static_cast<uint64_t>(sample_count) * static_cast<uint64_t>(f.bpe);
    return bytes == expected_bytes;
}

SparseVmHazardFlags make_vm_invalidate_flags(bool mutated) {
    SparseVmHazardFlags f = {};
    if (mutated) {
        f.vm_invalidation_required = true;
        f.utcl2_invalidate_required = true;
        f.gl2_invalidate_required = true;
        f.gcr_cntl = GM_NATIVE_GCR_CNTL_HOST_VISIBLE;
        f.ib_submit_flags = kSparseIbFlagEmitMemSync;
    }
    return f;
}

void push_coalesced_replace_op(std::vector<NativeVmVaOp> &ops,
                               uint32_t bo_handle,
                               uint64_t va,
                               uint64_t phys_off,
                               uint64_t size,
                               uint64_t vm_flags) {
    if (!ops.empty()) {
        NativeVmVaOp &last = ops.back();
        if (last.operation == kAmdgpuVaOpReplace &&
            last.bo_handle == bo_handle &&
            last.vm_flags == vm_flags &&
            last.va_address + last.map_size == va &&
            last.offset_in_bo + last.map_size == phys_off) {
            last.map_size += size;
            return;
        }
    }
    NativeVmVaOp op = {};
    op.operation = kAmdgpuVaOpReplace;
    op.bo_handle = bo_handle;
    op.va_address = va;
    op.offset_in_bo = phys_off;
    op.map_size = size;
    op.vm_flags = vm_flags;
    ops.push_back(op);
}

void push_unmap_to_prt_ops(std::vector<NativeVmVaOp> &ops,
                           uint64_t va,
                           uint64_t size) {
    /* Coalesce contiguous CLEAR + MAP(PRT) pairs when ranges are strictly adjacent. */
    if (ops.size() >= 2u) {
        NativeVmVaOp &prev_clear = ops[ops.size() - 2u];
        NativeVmVaOp &prev_prt = ops[ops.size() - 1u];
        if (prev_clear.operation == kAmdgpuVaOpClear &&
            prev_prt.operation == kAmdgpuVaOpMap &&
            prev_prt.vm_flags == kVmFlagPrt &&
            prev_clear.va_address + prev_clear.map_size == va &&
            prev_prt.va_address + prev_prt.map_size == va) {
            prev_clear.map_size += size;
            prev_prt.map_size += size;
            return;
        }
    }

    NativeVmVaOp clear_op = {};
    clear_op.operation = kAmdgpuVaOpClear;
    clear_op.bo_handle = 0u;
    clear_op.va_address = va;
    clear_op.offset_in_bo = 0ull;
    clear_op.map_size = size;
    clear_op.vm_flags = 0ull;
    ops.push_back(clear_op);

    NativeVmVaOp prt_op = {};
    prt_op.operation = kAmdgpuVaOpMap;
    prt_op.bo_handle = 0u;
    prt_op.va_address = va;
    prt_op.offset_in_bo = 0ull;
    prt_op.map_size = size;
    prt_op.vm_flags = kVmFlagPrt;
    ops.push_back(prt_op);
}

} // namespace

const char *sparse_prt_status_name(SparsePrtStatus status) {
    switch (status) {
    case SparsePrtStatus::Ok:                   return "Ok";
    case SparsePrtStatus::InvalidArg:           return "InvalidArg";
    case SparsePrtStatus::UnsupportedFormat:    return "UnsupportedFormat";
    case SparsePrtStatus::UnsupportedPageSize:  return "UnsupportedPageSize";
    case SparsePrtStatus::UnsupportedTexture:   return "UnsupportedTexture";
    case SparsePrtStatus::MisalignedAddress:    return "MisalignedAddress";
    case SparsePrtStatus::NonCanonicalAddress:  return "NonCanonicalAddress";
    case SparsePrtStatus::OutOfBounds:          return "OutOfBounds";
    case SparsePrtStatus::MipInTail:            return "MipInTail";
    case SparsePrtStatus::HeapOverflow:         return "HeapOverflow";
    case SparsePrtStatus::OutOfHeapPages:       return "OutOfHeapPages";
    case SparsePrtStatus::PhysicalPageConflict: return "PhysicalPageConflict";
    case SparsePrtStatus::NotInitialized:       return "NotInitialized";
    case SparsePrtStatus::IbOverflow:           return "IbOverflow";
    }
    return "Unknown";
}

SparsePrtStatus compute_sparse_texture_layout(const SparseTextureDesc &desc,
                                              SparseTextureLayout &out_layout,
                                              std::string *out_error) {
    out_layout = {};

    uint32_t page_bytes = 0u;
    if (desc.page_size == SparsePageSize::Size16KiB)
        page_bytes = kSparsePageSize16KiB;
    else if (desc.page_size == SparsePageSize::Size64KiB)
        page_bytes = kSparsePageSize64KiB;
    else
        return fail_sp(SparsePrtStatus::UnsupportedPageSize,
                       "Sparse page size must be 16 KiB or 64 KiB", out_error);

    const SparseFormatDesc *f = lookup_sparse_format(desc.pixel_format);
    if (!f) {
        return fail_sp(SparsePrtStatus::UnsupportedFormat,
                       "Pixel format is unsupported for sparse PRT textures", out_error);
    }

    const bool is_2d_like = (desc.texture_type == TextureType::Tex2D ||
                             desc.texture_type == TextureType::Tex2DArray ||
                             desc.texture_type == TextureType::TexCube ||
                             desc.texture_type == TextureType::TexCubeArray ||
                             desc.texture_type == TextureType::Tex2DMultisample ||
                             desc.texture_type == TextureType::Tex2DMultisampleArray);
    const bool is_3d = (desc.texture_type == TextureType::Tex3D);
    if (!is_2d_like && !is_3d) {
        return fail_sp(SparsePrtStatus::UnsupportedTexture,
                       "Sparse PRT textures support 2D, 2DArray, 2DMS, Cube, CubeArray, and 3D only",
                       out_error);
    }

    if (desc.width == 0u || desc.height == 0u || desc.depth == 0u ||
        desc.width > kSparseMaxTextureDim || desc.height > kSparseMaxTextureDim ||
        desc.depth > kSparseMaxTextureDim) {
        return fail_sp(SparsePrtStatus::OutOfBounds, "Texture dimensions out of range", out_error);
    }
    if (!is_3d && desc.depth != 1u) {
        return fail_sp(SparsePrtStatus::UnsupportedTexture,
                       "Non-3D sparse texture must have depth == 1", out_error);
    }
    if (desc.array_length == 0u || desc.array_length > kSparseMaxArrayLayers) {
        return fail_sp(SparsePrtStatus::OutOfBounds, "array_length out of range", out_error);
    }
    if (is_3d && desc.array_length != 1u) {
        return fail_sp(SparsePrtStatus::UnsupportedTexture,
                       "3D sparse texture must have array_length == 1", out_error);
    }
    if ((desc.texture_type == TextureType::TexCube || desc.texture_type == TextureType::TexCubeArray) &&
        (desc.width != desc.height || (desc.array_length % 6u) != 0u)) {
        return fail_sp(SparsePrtStatus::UnsupportedTexture,
                       "Cube sparse texture must be square with array_length multiple of 6", out_error);
    }

    const bool is_msaa_type = (desc.texture_type == TextureType::Tex2DMultisample ||
                               desc.texture_type == TextureType::Tex2DMultisampleArray);
    if (desc.sample_count != 1u && desc.sample_count != 2u &&
        desc.sample_count != 4u && desc.sample_count != 8u) {
        return fail_sp(SparsePrtStatus::UnsupportedTexture,
                       "sample_count must be 1, 2, 4, or 8", out_error);
    }
    if (!is_msaa_type && desc.sample_count != 1u) {
        return fail_sp(SparsePrtStatus::UnsupportedTexture,
                       "Non-MSAA texture type must have sample_count == 1", out_error);
    }
    if (is_msaa_type && desc.mipmap_levels != 1u) {
        return fail_sp(SparsePrtStatus::UnsupportedTexture,
                       "MSAA sparse texture must have mipmap_levels == 1", out_error);
    }

    const uint32_t max_mips = max_mip_count_for(desc.width, desc.height, desc.depth);
    if (desc.mipmap_levels == 0u || desc.mipmap_levels > max_mips ||
        desc.mipmap_levels > kSparseMaxMipLevels) {
        return fail_sp(SparsePrtStatus::OutOfBounds, "mipmap_levels out of range", out_error);
    }

    uint32_t tile_w = 0u, tile_h = 0u, tile_d = 0u;
    if (!compute_tile_shape(desc.texture_type, *f, desc.page_size, desc.sample_count,
                            tile_w, tile_h, tile_d)) {
        return fail_sp(SparsePrtStatus::UnsupportedFormat,
                       "Cannot derive GFX12 sparse tile shape for format/sample_count combination",
                       out_error);
    }

    /* Calculate per-level tile counts & firstMipInTail. */
    uint32_t first_tail = desc.mipmap_levels;
    uint64_t slice_tile_cursor = 0ull;
    uint64_t slice_byte_cursor = 0ull;
    uint64_t raw_tail_bytes = 0ull;

    for (uint32_t m = 0u; m < desc.mipmap_levels; ++m) {
        const uint32_t mw = std::max(1u, desc.width >> m);
        const uint32_t mh = std::max(1u, desc.height >> m);
        const uint32_t md = is_3d ? std::max(1u, desc.depth >> m) : 1u;

        SparseMipLevelInfo &lv = out_layout.levels[m];
        lv.mip_width = mw;
        lv.mip_height = mh;
        lv.mip_depth = md;

        const bool enters_tail = (first_tail < desc.mipmap_levels) ||
                                 (mw < tile_w) || (mh < tile_h) || (is_3d && md < tile_d);
        if (enters_tail) {
            if (first_tail == desc.mipmap_levels)
                first_tail = m;
            lv.in_mip_tail = true;
            lv.tiles_x = 0u;
            lv.tiles_y = 0u;
            lv.tiles_z = 0u;
            lv.tile_count = 0u;
            lv.first_tile_index = slice_tile_cursor;
            const uint64_t bw = (static_cast<uint64_t>(mw) + f->blk_w - 1ull) / f->blk_w;
            const uint64_t bh = (static_cast<uint64_t>(mh) + f->blk_h - 1ull) / f->blk_h;
            const uint64_t lvl_bytes = bw * bh * static_cast<uint64_t>(md) *
                                       static_cast<uint64_t>(desc.sample_count) *
                                       static_cast<uint64_t>(f->bpe);
            lv.byte_offset = slice_byte_cursor;
            lv.byte_size = lvl_bytes;
            raw_tail_bytes += lvl_bytes;
        } else {
            const uint32_t tx = (mw + tile_w - 1u) / tile_w;
            const uint32_t ty = (mh + tile_h - 1u) / tile_h;
            const uint32_t tz = is_3d ? ((md + tile_d - 1u) / tile_d) : 1u;
            const uint64_t tcnt_u64 = static_cast<uint64_t>(tx) *
                                      static_cast<uint64_t>(ty) *
                                      static_cast<uint64_t>(tz);
            if (tcnt_u64 == 0ull || tcnt_u64 > kSparseMaxTrackedTiles) {
                return fail_sp(SparsePrtStatus::OutOfBounds,
                               "Mip level tile count exceeds tracked cap", out_error);
            }
            const uint32_t tcnt = static_cast<uint32_t>(tcnt_u64);
            lv.in_mip_tail = false;
            lv.tiles_x = tx;
            lv.tiles_y = ty;
            lv.tiles_z = tz;
            lv.tile_count = tcnt;
            lv.first_tile_index = slice_tile_cursor;
            lv.byte_offset = slice_byte_cursor;
            lv.byte_size = tcnt_u64 * static_cast<uint64_t>(page_bytes);
            slice_tile_cursor += tcnt_u64;
            slice_byte_cursor += lv.byte_size;
        }
    }

    const uint64_t total_tiles = slice_tile_cursor * static_cast<uint64_t>(desc.array_length);
    if (total_tiles > kSparseMaxTrackedTiles) {
        return fail_sp(SparsePrtStatus::OutOfBounds,
                       "Total sparse texture tile count exceeds tracked cap", out_error);
    }

    uint64_t tail_bytes_aligned = 0ull;
    uint32_t tail_pages = 0u;
    if (first_tail < desc.mipmap_levels) {
        tail_bytes_aligned = align_up_u64(std::max<uint64_t>(raw_tail_bytes, 1ull), page_bytes);
        if (tail_bytes_aligned == 0ull)
            return fail_sp(SparsePrtStatus::OutOfBounds, "Mip tail size overflow", out_error);
        tail_pages = static_cast<uint32_t>(tail_bytes_aligned / page_bytes);
    }

    const uint64_t slice_vbytes = slice_byte_cursor + tail_bytes_aligned;
    const uint64_t total_vbytes_raw = slice_vbytes * static_cast<uint64_t>(desc.array_length);
    const uint64_t total_vbytes = align_up_u64(total_vbytes_raw, kTiled64KAlignBytes);
    if (total_vbytes == 0ull)
        return fail_sp(SparsePrtStatus::OutOfBounds, "Virtual reservation size overflow", out_error);

    out_layout.valid = true;
    out_layout.desc = desc;
    out_layout.page_size_bytes = page_bytes;
    out_layout.swizzle_mode = is_3d ? kAddr3_64KB_3D : kAddr3_64KB_2D;
    out_layout.tile_width_px = tile_w;
    out_layout.tile_height_px = tile_h;
    out_layout.tile_depth_px = tile_d;
    out_layout.bpe = f->bpe;
    out_layout.block_w = f->blk_w;
    out_layout.block_h = f->blk_h;
    out_layout.first_mip_in_tail = first_tail;
    out_layout.tail_size_in_bytes = tail_bytes_aligned;
    out_layout.tail_pages_per_slice = tail_pages;
    out_layout.tail_offset_in_slice = slice_byte_cursor;
    out_layout.tiles_per_slice = slice_tile_cursor;
    out_layout.total_addressable_tiles = total_tiles;
    out_layout.slice_virtual_bytes = slice_vbytes;
    out_layout.total_virtual_bytes = total_vbytes;
    return SparsePrtStatus::Ok;
}

SparsePrtStatus NativeSparsePageTableManager::init(const SparseTextureDesc &desc,
                                                   uint64_t virtual_va_base,
                                                   uint32_t heap_bo_handle,
                                                   uint64_t heap_size_bytes,
                                                   NativeVmVaOp &out_init_prt_op,
                                                   SparseVmHazardFlags &out_init_hazard,
                                                   std::string *out_error) {
    reset();
    out_init_prt_op = {};
    out_init_hazard = {};

    SparseTextureLayout lay = {};
    const SparsePrtStatus st = compute_sparse_texture_layout(desc, lay, out_error);
    if (st != SparsePrtStatus::Ok)
        return st;

    if (virtual_va_base == 0ull || !is_canonical_gpu_va(virtual_va_base)) {
        return fail_sp(SparsePrtStatus::NonCanonicalAddress,
                       "virtual_va_base must be non-zero canonical 48-bit GPU VA", out_error);
    }
    if ((virtual_va_base & (kTiled64KAlignBytes - 1ull)) != 0ull) {
        return fail_sp(SparsePrtStatus::MisalignedAddress,
                       "virtual_va_base must be 64 KiB aligned for GFX12 SW_64KB PRT", out_error);
    }
    if (virtual_va_base > UINT64_MAX - lay.total_virtual_bytes ||
        !is_canonical_gpu_va(virtual_va_base + lay.total_virtual_bytes - 1ull)) {
        return fail_sp(SparsePrtStatus::NonCanonicalAddress,
                       "Virtual reservation end VA overflows canonical 48-bit range", out_error);
    }

    if (heap_bo_handle == 0u || heap_size_bytes == 0ull) {
        return fail_sp(SparsePrtStatus::InvalidArg,
                       "heap_bo_handle and heap_size_bytes must be non-zero", out_error);
    }
    if ((heap_size_bytes % lay.page_size_bytes) != 0ull) {
        return fail_sp(SparsePrtStatus::MisalignedAddress,
                       "heap_size_bytes must be a multiple of sparse page_size_bytes", out_error);
    }
    const uint64_t total_pages_u64 = heap_size_bytes / lay.page_size_bytes;
    if (total_pages_u64 == 0ull || total_pages_u64 > kSparseMaxHeapPages) {
        return fail_sp(SparsePrtStatus::HeapOverflow,
                       "Sparse heap physical page count exceeds cap", out_error);
    }

    layout_ = lay;
    virtual_va_base_ = virtual_va_base;
    heap_bo_handle_ = heap_bo_handle;
    heap_size_bytes_ = heap_size_bytes;
    heap_total_pages_ = static_cast<uint32_t>(total_pages_u64);
    heap_allocated_pages_ = 0u;
    mapped_tile_count_ = 0ull;

    tile_to_page_.assign(static_cast<size_t>(lay.total_addressable_tiles), UINT32_MAX);
    page_in_use_.assign(heap_total_pages_, 0u);
    tail_slice_first_page_.assign(desc.array_length, UINT32_MAX);
    tail_slice_pages_.assign(desc.array_length, {});
    initialized_ = true;

    /* Initial VA op establishes PRT residency across the full virtual range. */
    out_init_prt_op.operation = kAmdgpuVaOpMap;
    out_init_prt_op.bo_handle = 0u;
    out_init_prt_op.va_address = virtual_va_base_;
    out_init_prt_op.offset_in_bo = 0ull;
    out_init_prt_op.map_size = lay.total_virtual_bytes;
    out_init_prt_op.vm_flags = kVmFlagPrt;
    out_init_hazard = make_vm_invalidate_flags(true);
    return SparsePrtStatus::Ok;
}

void NativeSparsePageTableManager::reset() {
    initialized_ = false;
    layout_ = {};
    virtual_va_base_ = 0ull;
    heap_bo_handle_ = 0u;
    heap_size_bytes_ = 0ull;
    heap_total_pages_ = 0u;
    heap_allocated_pages_ = 0u;
    mapped_tile_count_ = 0ull;
    tile_to_page_.clear();
    page_in_use_.clear();
    tail_slice_first_page_.clear();
    tail_slice_pages_.clear();
}

bool NativeSparsePageTableManager::tile_linear_index(uint32_t mip_level,
                                                     uint32_t slice,
                                                     uint32_t tx,
                                                     uint32_t ty,
                                                     uint32_t tz,
                                                     uint64_t &out_idx,
                                                     uint64_t &out_va) const {
    if (!initialized_)
        return false;
    if (slice >= layout_.desc.array_length || mip_level >= layout_.first_mip_in_tail)
        return false;
    const SparseMipLevelInfo &lv = layout_.levels[mip_level];
    if (lv.in_mip_tail || tx >= lv.tiles_x || ty >= lv.tiles_y || tz >= lv.tiles_z)
        return false;

    const uint64_t local_tile =
        (static_cast<uint64_t>(tz) * static_cast<uint64_t>(lv.tiles_y) + static_cast<uint64_t>(ty)) *
            static_cast<uint64_t>(lv.tiles_x) +
        static_cast<uint64_t>(tx);
    out_idx = static_cast<uint64_t>(slice) * layout_.tiles_per_slice + lv.first_tile_index + local_tile;
    out_va = virtual_va_base_ +
             static_cast<uint64_t>(slice) * layout_.slice_virtual_bytes +
             lv.byte_offset +
             local_tile * static_cast<uint64_t>(layout_.page_size_bytes);
    return true;
}

SparseBatchPlanResult NativeSparsePageTableManager::plan_and_apply_batch(
    const SparseTileUpdateRequest *requests,
    size_t request_count) {
    SparseBatchPlanResult res = {};
    if (!initialized_) {
        res.status = SparsePrtStatus::NotInitialized;
        res.error = "NativeSparsePageTableManager is not initialized";
        return res;
    }
    if (request_count == 0u) {
        res.valid = true;
        res.status = SparsePrtStatus::Ok;
        return res;
    }
    if (!requests) {
        res.status = SparsePrtStatus::InvalidArg;
        res.error = "requests pointer is null";
        return res;
    }

    /*
     * Two-phase atomic transaction:
     * Work on shadow copies of tile_to_page_ and page_in_use_ so ANY validation
     * or heap-capacity error fails closed with ZERO partial state mutation.
     */
    std::vector<uint32_t> next_tile_to_page = tile_to_page_;
    std::vector<uint8_t>  next_page_in_use = page_in_use_;
    uint32_t              next_alloc_pages = heap_allocated_pages_;
    uint64_t              next_mapped_tiles = mapped_tile_count_;
    std::vector<NativeVmVaOp> ops;
    uint64_t mapped_delta = 0ull;
    uint64_t unmapped_delta = 0ull;

    const uint64_t page_bytes = layout_.page_size_bytes;
    const uint64_t rw_vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc;
    uint32_t alloc_scan_hint = 0u;

    auto allocate_free_page = [&](uint32_t &out_page) -> bool {
        for (uint32_t step = 0u; step < heap_total_pages_; ++step) {
            const uint32_t idx = (alloc_scan_hint + step) % heap_total_pages_;
            if (next_page_in_use[idx] == 0u) {
                next_page_in_use[idx] = 1u;
                next_alloc_pages++;
                alloc_scan_hint = (idx + 1u) % heap_total_pages_;
                out_page = idx;
                return true;
            }
        }
        return false;
    };

    for (size_t r = 0u; r < request_count; ++r) {
        const SparseTileUpdateRequest &req = requests[r];
        if (req.mode != SparseMapMode::Map && req.mode != SparseMapMode::Unmap) {
            res.status = SparsePrtStatus::InvalidArg;
            res.error = "Invalid SparseMapMode";
            return res;
        }
        if (req.slice >= layout_.desc.array_length) {
            res.status = SparsePrtStatus::OutOfBounds;
            res.error = "Sparse update slice out of bounds";
            return res;
        }
        if (req.mip_level >= layout_.desc.mipmap_levels) {
            res.status = SparsePrtStatus::OutOfBounds;
            res.error = "Sparse update mip_level out of bounds";
            return res;
        }
        if (req.mip_level >= layout_.first_mip_in_tail) {
            res.status = SparsePrtStatus::MipInTail;
            res.error = "Cannot map/unmap individual tiles inside mip tail (use map_mip_tail)";
            return res;
        }

        const SparseMipLevelInfo &lv = layout_.levels[req.mip_level];
        if (req.width == 0u || req.height == 0u || req.depth == 0u) {
            res.status = SparsePrtStatus::OutOfBounds;
            res.error = "Sparse tile update region dimensions must be non-zero";
            return res;
        }
        if (static_cast<uint64_t>(req.origin_x) + static_cast<uint64_t>(req.width) > lv.tiles_x ||
            static_cast<uint64_t>(req.origin_y) + static_cast<uint64_t>(req.height) > lv.tiles_y ||
            static_cast<uint64_t>(req.origin_z) + static_cast<uint64_t>(req.depth) > lv.tiles_z) {
            res.status = SparsePrtStatus::OutOfBounds;
            res.error = "Sparse tile update region exceeds mip level tile dimensions";
            return res;
        }

        const uint64_t region_tiles = static_cast<uint64_t>(req.width) *
                                      static_cast<uint64_t>(req.height) *
                                      static_cast<uint64_t>(req.depth);
        uint32_t explicit_start_page = 0u;
        if (req.mode == SparseMapMode::Map && req.use_explicit_heap_offset) {
            if ((req.explicit_heap_offset % page_bytes) != 0ull) {
                res.status = SparsePrtStatus::MisalignedAddress;
                res.error = "explicit_heap_offset must be aligned to sparse page_size_bytes";
                return res;
            }
            const uint64_t region_bytes = region_tiles * page_bytes;
            if (req.explicit_heap_offset > heap_size_bytes_ ||
                region_bytes > heap_size_bytes_ - req.explicit_heap_offset) {
                res.status = SparsePrtStatus::HeapOverflow;
                res.error = "Explicit heap offset + region bytes exceeds sparse heap size";
                return res;
            }
            explicit_start_page = static_cast<uint32_t>(req.explicit_heap_offset / page_bytes);
        } else if (req.mode == SparseMapMode::Unmap && req.use_explicit_heap_offset) {
            res.status = SparsePrtStatus::InvalidArg;
            res.error = "explicit_heap_offset is not valid for Unmap operations";
            return res;
        }

        uint32_t explicit_cursor = 0u;
        for (uint32_t dz = 0u; dz < req.depth; ++dz) {
            for (uint32_t dy = 0u; dy < req.height; ++dy) {
                for (uint32_t dx = 0u; dx < req.width; ++dx) {
                    uint64_t lin = 0ull;
                    uint64_t va = 0ull;
                    if (!tile_linear_index(req.mip_level, req.slice,
                                           req.origin_x + dx, req.origin_y + dy, req.origin_z + dz,
                                           lin, va)) {
                        res.status = SparsePrtStatus::OutOfBounds;
                        res.error = "Computed tile coordinate out of bounds";
                        return res;
                    }
                    const uint32_t cur_page = next_tile_to_page[static_cast<size_t>(lin)];

                    if (req.mode == SparseMapMode::Map) {
                        if (req.use_explicit_heap_offset) {
                            const uint32_t target_page = explicit_start_page + explicit_cursor++;
                            if (target_page >= heap_total_pages_) {
                                res.status = SparsePrtStatus::HeapOverflow;
                                res.error = "Explicit heap page out of bounds";
                                return res;
                            }
                            if (cur_page == target_page) {
                                /* Already mapped to this exact physical page: idempotent no-op. */
                                continue;
                            }
                            if (next_page_in_use[target_page] != 0u) {
                                res.status = SparsePrtStatus::PhysicalPageConflict;
                                res.error = "Explicit physical heap page is already assigned";
                                return res;
                            }
                            if (cur_page != UINT32_MAX) {
                                next_page_in_use[cur_page] = 0u;
                                next_alloc_pages--;
                            } else {
                                next_mapped_tiles++;
                            }
                            next_page_in_use[target_page] = 1u;
                            next_alloc_pages++;
                            next_tile_to_page[static_cast<size_t>(lin)] = target_page;
                            push_coalesced_replace_op(ops, heap_bo_handle_, va,
                                                      static_cast<uint64_t>(target_page) * page_bytes,
                                                      page_bytes, rw_vm_flags);
                            mapped_delta++;
                        } else {
                            if (cur_page != UINT32_MAX) {
                                /* Already mapped: idempotent no-op. */
                                continue;
                            }
                            uint32_t phys_page = 0u;
                            if (!allocate_free_page(phys_page)) {
                                res.status = SparsePrtStatus::OutOfHeapPages;
                                res.error = "MTLHeap sparse physical page pool exhausted";
                                return res;
                            }
                            next_tile_to_page[static_cast<size_t>(lin)] = phys_page;
                            next_mapped_tiles++;
                            push_coalesced_replace_op(ops, heap_bo_handle_, va,
                                                      static_cast<uint64_t>(phys_page) * page_bytes,
                                                      page_bytes, rw_vm_flags);
                            mapped_delta++;
                        }
                    } else {
                        /* SparseMapMode::Unmap: release page and revert VA range to PRT. */
                        if (cur_page == UINT32_MAX) {
                            /* Already unmapped (PRT): idempotent no-op. */
                            continue;
                        }
                        next_page_in_use[cur_page] = 0u;
                        next_alloc_pages--;
                        next_tile_to_page[static_cast<size_t>(lin)] = UINT32_MAX;
                        next_mapped_tiles--;
                        push_unmap_to_prt_ops(ops, va, page_bytes);
                        unmapped_delta++;
                    }
                }
            }
        }
    }

    /* Commit shadow state atomically now that the entire batch validated cleanly. */
    tile_to_page_ = std::move(next_tile_to_page);
    page_in_use_ = std::move(next_page_in_use);
    heap_allocated_pages_ = next_alloc_pages;
    mapped_tile_count_ = next_mapped_tiles;

    res.valid = true;
    res.status = SparsePrtStatus::Ok;
    res.hazard_flags = make_vm_invalidate_flags(!ops.empty());
    res.va_ops = std::move(ops);
    res.tiles_mapped = mapped_delta;
    res.tiles_unmapped = unmapped_delta;
    return res;
}

SparseBatchPlanResult NativeSparsePageTableManager::map_mip_tail(uint32_t slice,
                                                                 bool use_explicit_heap_offset,
                                                                 uint64_t explicit_heap_offset) {
    SparseBatchPlanResult res = {};
    if (!initialized_) {
        res.status = SparsePrtStatus::NotInitialized;
        res.error = "NativeSparsePageTableManager is not initialized";
        return res;
    }
    if (slice >= layout_.desc.array_length) {
        res.status = SparsePrtStatus::OutOfBounds;
        res.error = "Mip tail slice out of bounds";
        return res;
    }
    if (layout_.tail_pages_per_slice == 0u || layout_.tail_size_in_bytes == 0ull) {
        res.valid = true;
        res.status = SparsePrtStatus::Ok;
        return res;
    }

    const uint64_t page_bytes = layout_.page_size_bytes;
    const uint32_t need_pages = layout_.tail_pages_per_slice;
    uint32_t explicit_start_page = 0u;
    if (use_explicit_heap_offset) {
        if ((explicit_heap_offset % page_bytes) != 0ull) {
            res.status = SparsePrtStatus::MisalignedAddress;
            res.error = "Mip tail explicit_heap_offset misaligned";
            return res;
        }
        if (explicit_heap_offset > heap_size_bytes_ ||
            layout_.tail_size_in_bytes > heap_size_bytes_ - explicit_heap_offset) {
            res.status = SparsePrtStatus::HeapOverflow;
            res.error = "Mip tail explicit_heap_offset overflows sparse heap";
            return res;
        }
        explicit_start_page = static_cast<uint32_t>(explicit_heap_offset / page_bytes);
    }
    if (!tail_slice_pages_[slice].empty()) {
        if (use_explicit_heap_offset &&
            explicit_start_page != tail_slice_first_page_[slice]) {
            res.status = SparsePrtStatus::PhysicalPageConflict;
            res.error = "Mip tail is already mapped to a different heap offset";
            return res;
        }
        /* Already mapped to the requested (or automatic) location: no-op. */
        res.valid = true;
        res.status = SparsePrtStatus::Ok;
        return res;
    }

    const uint64_t tail_va = virtual_va_base_ +
                             static_cast<uint64_t>(slice) * layout_.slice_virtual_bytes +
                             layout_.tail_offset_in_slice;

    std::vector<uint8_t> next_page_in_use = page_in_use_;
    std::vector<uint32_t> chosen;
    chosen.reserve(need_pages);

    if (use_explicit_heap_offset) {
        for (uint32_t k = 0u; k < need_pages; ++k) {
            const uint32_t p = explicit_start_page + k;
            if (p >= heap_total_pages_ || next_page_in_use[p] != 0u) {
                res.status = SparsePrtStatus::PhysicalPageConflict;
                res.error = "Mip tail explicit physical page already in use";
                return res;
            }
            next_page_in_use[p] = 1u;
            chosen.push_back(p);
        }
    } else {
        for (uint32_t p = 0u; p < heap_total_pages_ && chosen.size() < need_pages; ++p) {
            if (next_page_in_use[p] == 0u) {
                next_page_in_use[p] = 1u;
                chosen.push_back(p);
            }
        }
        if (chosen.size() < need_pages) {
            res.status = SparsePrtStatus::OutOfHeapPages;
            res.error = "Insufficient free sparse heap pages for mip tail";
            return res;
        }
    }

    const uint64_t rw_vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc;
    std::vector<NativeVmVaOp> ops;
    for (uint32_t k = 0u; k < need_pages; ++k) {
        push_coalesced_replace_op(ops, heap_bo_handle_,
                                  tail_va + static_cast<uint64_t>(k) * page_bytes,
                                  static_cast<uint64_t>(chosen[k]) * page_bytes,
                                  page_bytes, rw_vm_flags);
    }

    page_in_use_ = std::move(next_page_in_use);
    heap_allocated_pages_ += need_pages;
    tail_slice_first_page_[slice] = chosen[0];
    tail_slice_pages_[slice] = std::move(chosen);

    res.valid = true;
    res.status = SparsePrtStatus::Ok;
    res.va_ops = std::move(ops);
    res.hazard_flags = make_vm_invalidate_flags(true);
    res.tiles_mapped = need_pages;
    return res;
}

SparseBatchPlanResult NativeSparsePageTableManager::unmap_mip_tail(uint32_t slice) {
    SparseBatchPlanResult res = {};
    if (!initialized_) {
        res.status = SparsePrtStatus::NotInitialized;
        res.error = "NativeSparsePageTableManager is not initialized";
        return res;
    }
    if (slice >= layout_.desc.array_length) {
        res.status = SparsePrtStatus::OutOfBounds;
        res.error = "Mip tail slice out of bounds";
        return res;
    }
    if (tail_slice_pages_[slice].empty()) {
        res.valid = true;
        res.status = SparsePrtStatus::Ok;
        return res;
    }

    const uint64_t tail_va = virtual_va_base_ +
                             static_cast<uint64_t>(slice) * layout_.slice_virtual_bytes +
                             layout_.tail_offset_in_slice;
    const uint32_t freed = static_cast<uint32_t>(tail_slice_pages_[slice].size());
    for (uint32_t p : tail_slice_pages_[slice])
        page_in_use_[p] = 0u;
    heap_allocated_pages_ -= freed;
    tail_slice_pages_[slice].clear();
    tail_slice_first_page_[slice] = UINT32_MAX;

    std::vector<NativeVmVaOp> ops;
    push_unmap_to_prt_ops(ops, tail_va, layout_.tail_size_in_bytes);

    res.valid = true;
    res.status = SparsePrtStatus::Ok;
    res.va_ops = std::move(ops);
    res.hazard_flags = make_vm_invalidate_flags(true);
    res.tiles_unmapped = freed;
    return res;
}

bool NativeSparsePageTableManager::query_tile_state(uint32_t mip_level,
                                                    uint32_t slice,
                                                    uint32_t tx,
                                                    uint32_t ty,
                                                    uint32_t tz,
                                                    SparseTileState &out_state) const {
    out_state = {};
    uint64_t lin = 0ull;
    uint64_t va = 0ull;
    if (!tile_linear_index(mip_level, slice, tx, ty, tz, lin, va))
        return false;
    const uint32_t page = tile_to_page_[static_cast<size_t>(lin)];
    out_state.virtual_va = va;
    out_state.heap_page_index = page;
    out_state.mapped = (page != UINT32_MAX);
    out_state.heap_offset = out_state.mapped
                                ? (static_cast<uint64_t>(page) * static_cast<uint64_t>(layout_.page_size_bytes))
                                : 0ull;
    return true;
}

bool NativeSparsePageTableManager::is_mip_tail_mapped(uint32_t slice) const {
    if (!initialized_ || slice >= layout_.desc.array_length)
        return false;
    return !tail_slice_pages_[slice].empty();
}

SparsePrtStatus emit_sparse_vm_invalidate_gfx(gm_native_gfx_ib_chain_t *chain,
                                              gm_native_hazard_tracker_t *hazard,
                                              const SparseVmHazardFlags &flags,
                                              std::string *out_error) {
    if (!chain)
        return fail_sp(SparsePrtStatus::InvalidArg, "Null GFX IB chain", out_error);
    if (!flags.vm_invalidation_required)
        return SparsePrtStatus::Ok;

    if (!gm_native_gfx_emit_barrier(chain, GM_NATIVE_BARRIER_HOST_VISIBLE, true, true, true))
        return fail_sp(SparsePrtStatus::IbOverflow, "IB overflow emitting sparse VM GFX barrier", out_error);

    if (hazard) {
        gm_native_hazard_op_t op = {};
        op.requires_device_barrier = true;
        (void)gm_native_hazard_evaluate_and_record(hazard, &op);
    }
    return SparsePrtStatus::Ok;
}

SparsePrtStatus emit_sparse_vm_invalidate_compute(gm_native_compute_ib_t *ib,
                                                  gm_native_hazard_tracker_t *hazard,
                                                  const SparseVmHazardFlags &flags,
                                                  std::string *out_error) {
    if (!ib)
        return fail_sp(SparsePrtStatus::InvalidArg, "Null compute IB", out_error);
    if (!flags.vm_invalidation_required)
        return SparsePrtStatus::Ok;

    if (!gm_native_ib_emit_barrier(ib, GM_NATIVE_BARRIER_HOST_VISIBLE))
        return fail_sp(SparsePrtStatus::IbOverflow, "IB overflow emitting sparse VM compute barrier", out_error);

    if (hazard) {
        gm_native_hazard_op_t op = {};
        op.requires_device_barrier = true;
        (void)gm_native_hazard_evaluate_and_record(hazard, &op);
    }
    return SparsePrtStatus::Ok;
}

} // namespace gm::native
