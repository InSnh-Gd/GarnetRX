/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_surface.h - Pure-native GFX12 surface layout computation via Mesa
 * ac_compute_surface / libaddrlib (SW_64KB_2D + Inline DCC + mip/array/3D),
 * Metal MTLPixelFormat -> Pipe/GFX12 format & swizzle table, GFX12 SQ_IMG_RSRC
 * (8 DW) and SQ_IMG_SAMP (4 DW) descriptor builders via ac_descriptors, and
 * Tier-2 global descriptor heap with mandatory valid zero-page sentinel slot.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_SURFACE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_SURFACE_H

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct radeon_info;
struct radeon_surf;

namespace gm::native {

/* Metal pixel format numeric values (matching MTLPixelFormat). */
enum class PixelFormat : uint32_t {
    Invalid              = 0u,
    A8Unorm              = 1u,
    R8Unorm              = 10u,
    R8Unorm_sRGB         = 11u,
    R8Snorm              = 12u,
    R8Uint               = 13u,
    R8Sint               = 14u,
    R16Unorm             = 20u,
    R16Snorm             = 22u,
    R16Uint              = 23u,
    R16Sint              = 24u,
    R16Float             = 25u,
    RG8Unorm             = 30u,
    RG8Unorm_sRGB        = 31u,
    RG8Snorm             = 32u,
    RG8Uint              = 33u,
    RG8Sint              = 34u,
    R32Uint              = 53u,
    R32Sint              = 54u,
    R32Float             = 55u,
    RG16Unorm            = 60u,
    RG16Snorm            = 62u,
    RG16Uint             = 63u,
    RG16Sint             = 64u,
    RG16Float            = 65u,
    RGBA8Unorm           = 70u,
    RGBA8Unorm_sRGB      = 71u,
    RGBA8Snorm           = 72u,
    RGBA8Uint            = 73u,
    RGBA8Sint            = 74u,
    BGRA8Unorm           = 80u,
    BGRA8Unorm_sRGB      = 81u,
    RGB10A2Unorm         = 90u,
    RGB10A2Uint          = 91u,
    RG11B10Float         = 92u,
    RGB9E5Float          = 93u,
    BGR10A2Unorm         = 94u,
    RG32Uint             = 103u,
    RG32Sint             = 104u,
    RG32Float            = 105u,
    RGBA16Unorm          = 110u,
    RGBA16Snorm          = 112u,
    RGBA16Uint           = 113u,
    RGBA16Sint           = 114u,
    RGBA16Float          = 115u,
    RGBA32Uint           = 123u,
    RGBA32Sint           = 124u,
    RGBA32Float          = 125u,
    BC1_RGBA             = 130u,
    BC1_RGBA_sRGB        = 131u,
    BC2_RGBA             = 132u,
    BC2_RGBA_sRGB        = 133u,
    BC3_RGBA             = 134u,
    BC3_RGBA_sRGB        = 135u,
    BC4_RUnorm           = 140u,
    BC4_RSnorm           = 141u,
    BC5_RGUnorm          = 142u,
    BC5_RGSnorm          = 143u,
    BC6H_RGBFloat        = 150u,
    BC6H_RGBUfloat       = 151u,
    BC7_RGBAUnorm        = 152u,
    BC7_RGBAUnorm_sRGB   = 153u,
    Depth16Unorm          = 250u,
    Depth32Float          = 252u,
    Stencil8              = 253u,
    Depth24Unorm_Stencil8 = 255u,
    Depth32Float_Stencil8 = 260u,
    X32_Stencil8          = 261u,
    BGRA10_XR             = 552u,
    BGRA10_XR_sRGB        = 553u,
    BGR10_XR              = 554u,
    BGR10_XR_sRGB         = 555u,
};

/* Metal texture types (matching MTLTextureType). */
enum class TextureType : uint32_t {
    Tex1D          = 0u,
    Tex1DArray     = 1u,
    Tex2D          = 2u,
    Tex2DArray     = 3u,
    Tex2DMultisample = 4u,
    TexCube        = 5u,
    TexCubeArray   = 6u,
    Tex3D          = 7u,
    Tex2DMultisampleArray = 8u,
    TexBuffer      = 9u,
};

/* Metal texture swizzle components (matching MTLTextureSwizzle). */
enum class SwizzleChannel : uint8_t {
    Zero  = 0u,
    One   = 1u,
    Red   = 2u,
    Green = 3u,
    Blue  = 4u,
    Alpha = 5u,
};

struct SwizzleChannels {
    SwizzleChannel r = SwizzleChannel::Red;
    SwizzleChannel g = SwizzleChannel::Green;
    SwizzleChannel b = SwizzleChannel::Blue;
    SwizzleChannel a = SwizzleChannel::Alpha;
};

/* GFX12 ADDR3 swizzle modes (matching Mesa addrtypes.h Addr3SwizzleMode). */
inline constexpr uint8_t kAddr3Linear    = 0u;
inline constexpr uint8_t kAddr3_256B_2D  = 1u;
inline constexpr uint8_t kAddr3_4KB_2D   = 2u;
inline constexpr uint8_t kAddr3_64KB_2D  = 3u;
inline constexpr uint8_t kAddr3_256KB_2D = 4u;
inline constexpr uint8_t kAddr3_4KB_3D   = 5u;
inline constexpr uint8_t kAddr3_64KB_3D  = 6u;
inline constexpr uint8_t kAddr3_256KB_3D = 7u;

struct PixelFormatInfo {
    PixelFormat mtl_format      = PixelFormat::Invalid;
    uint32_t    pipe_format     = 0; /* Mesa enum pipe_format for sampling/compute */
    uint32_t    view_pipe_format = 0; /* Depth/stencil plane sampling pipe_format */
    uint8_t     bpe             = 0; /* Bytes per pixel/block (depth plane bpe for Z32F_S8) */
    uint8_t     blk_w           = 1;
    uint8_t     blk_h           = 1;
    uint8_t     channels        = 0;
    bool        is_srgb         = false;
    bool        is_compressed   = false;
    bool        is_depth        = false;
    bool        is_stencil      = false;
    /* Hardware component swizzle matching Mesa PIPE_SWIZZLE_{X,Y,Z,W,0,1}. */
    uint8_t     pipe_swizzle[4] = {0, 1, 2, 3};
};

/* Lookup Metal pixel format metadata; returns nullptr for unsupported formats. */
const PixelFormatInfo *lookup_pixel_format(PixelFormat fmt);
/* Full table enumeration for validation and capability reporting. */
const PixelFormatInfo *pixel_format_table(size_t *out_count);

struct NativeTextureDesc {
    TextureType texture_type      = TextureType::Tex2D;
    PixelFormat pixel_format      = PixelFormat::RGBA8Unorm;
    uint32_t    width             = 1;
    uint32_t    height            = 1;
    uint32_t    depth             = 1;
    uint32_t    mipmap_levels     = 1;
    uint32_t    array_length      = 1;
    uint32_t    sample_count      = 1;
    bool        linear            = false;
    bool        force_sw_64kb_2d  = false;
    bool        allow_dcc         = true;
    bool        scanout           = false;
    bool        storage_write     = false;
    bool        sparse            = false;
};

inline constexpr bool native_texture_dcc_allowed(const NativeTextureDesc &desc) {
    return desc.allow_dcc && (desc.mipmap_levels <= 1u || desc.array_length <= 1u);
}

struct NativeTextureViewDesc {
    TextureType     view_type    = TextureType::Tex2D;
    PixelFormat     view_format  = PixelFormat::Invalid; /* Invalid => base format */
    uint32_t        first_level  = 0;
    uint32_t        level_count  = 0; /* 0 => remaining levels */
    uint32_t        first_layer  = 0;
    uint32_t        layer_count  = 0; /* 0 => remaining layers */
    float           min_lod      = 0.0f;
    SwizzleChannels swizzle      = {};
    bool            is_stencil   = false;
    bool            uav3d        = false;
    bool            allow_dcc    = true;
    bool            write_compress_enable = true;
};

struct NativeSurfaceLayout {
    NativeSurfaceLayout();
    ~NativeSurfaceLayout();
    NativeSurfaceLayout(const NativeSurfaceLayout &other);
    NativeSurfaceLayout &operator=(const NativeSurfaceLayout &other);
    NativeSurfaceLayout(NativeSurfaceLayout &&other) noexcept;
    NativeSurfaceLayout &operator=(NativeSurfaceLayout &&other) noexcept;

    NativeTextureDesc desc            = {};
    uint64_t          total_size      = 0;
    uint64_t          surf_size       = 0;
    uint64_t          stencil_offset  = 0;
    uint64_t          stencil_size    = 0;
    uint64_t          surf_slice_size = 0;
    uint64_t          alignment       = 0;
    uint32_t          surf_pitch      = 0;
    uint8_t           swizzle_mode    = 0;
    uint8_t           stencil_swizzle_mode = 0;
    uint8_t           tile_swizzle    = 0;
    bool              is_linear       = false;
    bool              has_stencil     = false;
    bool              gfx12_dcc_enabled = false;
    uint8_t           dcc_max_compressed_block_size = 0; /* Mesa 27: 0=64B, 1=128B, 2=256B */
    bool              has_hiz         = false;
    uint64_t          hiz_offset      = 0;
    uint32_t          hiz_size        = 0;
    uint32_t          hiz_slice_size  = 0;
    uint16_t          hiz_width_in_tiles  = 0;
    uint16_t          hiz_height_in_tiles = 0;
    uint8_t           hiz_swizzle_mode    = 0;
    uint8_t           hiz_alignment_log2  = 0;
    bool              valid           = false;

    /* Per-level placement inside a slice of a linear surface; pitch is in blocks. */
    void linear_level(uint32_t level, uint64_t &offset, uint32_t &pitch) const;

    /* Override a single-mip, single-layer linear surface's row pitch (in pixels/blocks)
     * and slice byte size, updating both wrapper fields and the underlying radeon_surf
     * so build_image_descriptor() encodes the exact GFX12 SQ_IMG_RSRC pitch. Fails closed
     * unless linear, single-mip/layer/depth, and 128-byte aligned (ac_descriptors.c:785). */
    bool set_linear_pitch(uint32_t pitch_px, uint64_t slice_bytes);

    const struct radeon_surf *radeon_surface() const;
    struct radeon_surf *radeon_surface_mut();

private:
    struct Storage;
    std::unique_ptr<Storage> storage_;
};

/* Metal sampler enums (matching MTLSampler* values). */
enum class SamplerAddressMode : uint32_t {
    ClampToEdge        = 0u,
    MirrorClampToEdge  = 1u,
    Repeat             = 2u,
    MirrorRepeat       = 3u,
    ClampToZero        = 4u,
    ClampToBorderColor = 5u,
};

enum class SamplerMinMagFilter : uint32_t {
    Nearest = 0u,
    Linear  = 1u,
};

enum class SamplerMipFilter : uint32_t {
    NotMipmapped = 0u,
    Nearest      = 1u,
    Linear       = 2u,
};

enum class SamplerBorderColor : uint32_t {
    TransparentBlack = 0u,
    OpaqueBlack      = 1u,
    OpaqueWhite      = 2u,
    Custom           = 3u, /* border_color_index names the entry of the color table */
};

enum class CompareFunction : uint32_t {
    Never        = 0u,
    Less         = 1u,
    Equal        = 2u,
    LessEqual    = 3u,
    Greater      = 4u,
    NotEqual     = 5u,
    GreaterEqual = 6u,
    Always       = 7u,
};

enum class SamplerReductionMode : uint32_t { WeightedAverage = 0, Minimum = 1, Maximum = 2 };

struct NativeSamplerDesc {
    SamplerAddressMode  s_address_mode     = SamplerAddressMode::ClampToEdge;
    SamplerAddressMode  t_address_mode     = SamplerAddressMode::ClampToEdge;
    SamplerAddressMode  r_address_mode     = SamplerAddressMode::ClampToEdge;
    SamplerMinMagFilter min_filter         = SamplerMinMagFilter::Nearest;
    SamplerMinMagFilter mag_filter         = SamplerMinMagFilter::Nearest;
    SamplerMipFilter    mip_filter         = SamplerMipFilter::NotMipmapped;
    uint32_t            max_anisotropy     = 1u;
    float               lod_min_clamp      = 0.0f;
    float               lod_max_clamp      = 17.0f;
    float               lod_bias           = 0.0f;
    bool                normalized_coords  = true;
    bool                compare_enable     = false;
    CompareFunction     compare_function   = CompareFunction::Never;
    SamplerBorderColor  border_color       = SamplerBorderColor::TransparentBlack;
    SamplerReductionMode reduction_mode    = SamplerReductionMode::WeightedAverage;
    uint32_t            border_color_index = 0u;
    bool                cube_seams         = false; /* filter inside one cube face only */
};

/* GFX12 SQ_IMG_RSRC_WORD3.BC_SWIZZLE[27:25] values (verified against Mesa ac_formats.c). */
inline constexpr uint32_t kGfx12BcSwizzleXyzw = 0u;
inline constexpr uint32_t kGfx12BcSwizzleXwyz = 1u;
inline constexpr uint32_t kGfx12BcSwizzleWzyx = 2u;
inline constexpr uint32_t kGfx12BcSwizzleWxyz = 3u;
inline constexpr uint32_t kGfx12BcSwizzleZyxw = 4u;
inline constexpr uint32_t kGfx12BcSwizzleYxwz = 5u;

/* Apple GPU calculate_unclamped_lod returns -128.0 when quad derivatives are zero
 * (lowered in the shader compiler; GFX12 SQ_IMG_SAMP MIN/MAX_LOD are unsigned [0..17]). */
inline constexpr float kMetalZeroDerivUnclampedLod = -128.0f;

/*
 * Derive GFX12 SQ_IMG_RSRC_WORD3.BC_SWIZZLE from a format's base pipe_swizzle[4]
 * (0=X, 1=Y, 2=Z, 3=W, 4=0, 5=1) so border colors (transparent/opaque black & white,
 * custom table entries) land in the format's memory channel order before DST_SEL is
 * applied — including ARGB ({Y,Z,W,X} -> WXYZ) so opaque black does not read as blue.
 */
inline constexpr uint32_t compute_gfx12_bc_swizzle(const uint8_t pipe_swizzle[4],
                                                   bool is_stencil = false) {
    if (is_stencil)
        return kGfx12BcSwizzleXyzw;
    if (pipe_swizzle[3] == 0u) /* PIPE_SWIZZLE_X in alpha slot (A8, ARGB, ABGR) */
        return (pipe_swizzle[2] == 1u) ? kGfx12BcSwizzleWzyx : kGfx12BcSwizzleWxyz;
    if (pipe_swizzle[0] == 0u) /* PIPE_SWIZZLE_X in red slot (RGBA, R8, RG8, RABG) */
        return (pipe_swizzle[1] == 1u) ? kGfx12BcSwizzleXyzw : kGfx12BcSwizzleXwyz;
    if (pipe_swizzle[1] == 0u) /* PIPE_SWIZZLE_X in green slot (GRAB) */
        return kGfx12BcSwizzleYxwz;
    if (pipe_swizzle[2] == 0u) /* PIPE_SWIZZLE_X in blue slot (BGRA) */
        return kGfx12BcSwizzleZyxw;
    return kGfx12BcSwizzleXyzw;
}

struct Gfx12SamplerLodClamps {
    float min_lod  = 0.0f;
    float max_lod  = 0.0f;
    float lod_bias = 0.0f;
};

/* Sanitize and clamp Metal sampler LOD parameters to valid GFX12 SQ_IMG_SAMP fixed-point
 * ranges (MIN/MAX_LOD unsigned 5.8 in [0, 17], LOD_BIAS signed 6.8 in [-32, 31]), guarding
 * against NaN / -128 / FLT_MAX / min > max so descriptor packing never sees UB or wraps. */
inline Gfx12SamplerLodClamps sanitize_gfx12_sampler_lod(const NativeSamplerDesc &desc) {
    Gfx12SamplerLodClamps out;
    const bool no_mip = (desc.mip_filter == SamplerMipFilter::NotMipmapped) || !desc.normalized_coords;
    if (no_mip) {
        out.min_lod = 0.0f;
        out.max_lod = 0.0f;
    } else {
        const float raw_min = std::isnan(desc.lod_min_clamp) ? 0.0f : desc.lod_min_clamp;
        const float raw_max = std::isnan(desc.lod_max_clamp) ? 17.0f : desc.lod_max_clamp;
        out.min_lod = std::clamp(raw_min, 0.0f, 17.0f);
        out.max_lod = std::clamp(raw_max, out.min_lod, 17.0f);
    }
    const float raw_bias = std::isnan(desc.lod_bias) ? 0.0f : desc.lod_bias;
    out.lod_bias = std::clamp(raw_bias, -32.0f, 31.0f);
    return out;
}

/*
 * Direct Mesa ac_addrlib + ac_compute_surface + ac_descriptors context for GFX12.
 * Can initialize from either a live Garnet.kext radeon_info or synthetic GFX12
 * SKU geometry (Navi 44 / Navi 48) for offline host verification.
 */
class NativeSurfaceContext {
public:
    NativeSurfaceContext();
    ~NativeSurfaceContext();

    NativeSurfaceContext(const NativeSurfaceContext &) = delete;
    NativeSurfaceContext &operator=(const NativeSurfaceContext &) = delete;

    bool init_from_radeon_info(const struct radeon_info *info, std::string &out_error);
    bool init_for_gfx12_sku(bool is_navi48,
                            uint32_t num_se,
                            uint32_t num_cu,
                            uint64_t vram_bytes,
                            uint64_t visible_vram_bytes,
                            std::string &out_error);
    bool init_for_gfx12_sku_rev(bool is_navi48,
                                uint32_t chip_rev,
                                uint32_t num_se,
                                uint32_t num_cu,
                                uint64_t vram_bytes,
                                uint64_t visible_vram_bytes,
                                std::string &out_error);
    void shutdown();

    bool is_initialized() const;
    uint64_t max_alignment() const;
    const struct radeon_info *radeon_info() const;

    /* Compute GFX12 surface layout via Mesa ac_compute_surface / libaddrlib. */
    bool compute_layout(const NativeTextureDesc &desc,
                        NativeSurfaceLayout &out_layout,
                        std::string &out_error) const;

    bool sparse_texel_offset(const NativeSurfaceLayout &layout, uint32_t level,
                             uint32_t x, uint32_t y, uint64_t &offset, uint32_t z = 0, uint32_t sample = 0) const;

    /* Materialize GFX12 8-DW SQ_IMG_RSRC descriptor via Mesa ac_descriptors. */
    bool build_image_descriptor(const NativeSurfaceLayout &layout,
                                uint64_t gpu_va,
                                const NativeTextureViewDesc &view,
                                uint32_t out_desc[8],
                                std::string &out_error) const;

    /* Typed buffer view (V#, 4 DW, rest zero): texture_buffer accesses are buffer instructions. */
    bool build_buffer_texture_descriptor(PixelFormat format,
                                         uint64_t gpu_va,
                                         uint64_t elements,
                                         uint32_t out_desc[8],
                                         std::string &out_error) const;

    /* Materialize GFX12 4-DW SQ_IMG_SAMP descriptor via Mesa ac_descriptors. */
    bool build_sampler_descriptor(const NativeSamplerDesc &desc,
                                  uint32_t out_desc[4],
                                  std::string &out_error) const;

    /*
     * Build a valid GFX12 zero-page sentinel SQ_IMG_RSRC descriptor (1x1 RGBA8
     * linear backed by zero_page_gpu_va) for Tier-2 heap clamping & unbound slots.
     */
    bool build_zero_page_image_sentinel(uint64_t zero_page_gpu_va,
                                        uint32_t out_desc[8],
                                        std::string &out_error) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/*
 * Tier-2 Global Descriptor Heap (8-DW SQ_IMG_RSRC or 4-DW SQ_IMG_SAMP):
 * - Resides in a caller-provided VRAM/GTT buffer (gpu_va + cpu_ptr).
 * - Reserves index (heap_count - 1) permanently as a valid zero-page sentinel
 *   descriptor so shader clamping min(gpuResourceID, heap_count - 1) never faults.
 * - Initializes all free slots and reverts freed slots to the valid sentinel.
 */
class NativeDescriptorHeap {
public:
    static constexpr uint32_t kImageDescDwords   = 8u;
    static constexpr uint32_t kSamplerDescDwords = 4u;

    NativeDescriptorHeap() = default;
    ~NativeDescriptorHeap() = default;

    bool init(uint32_t *cpu_backing,
              uint64_t gpu_va,
              uint32_t heap_count,
              uint32_t stride_dwords,
              const uint32_t *sentinel_desc,
              std::string &out_error);

    /* Move to a larger backing. Indices stay valid; the caller keeps the old backing alive for
     * work already submitted with its address. */
    bool grow(uint32_t *cpu_backing, uint64_t gpu_va, uint32_t heap_count);

    bool alloc_slot(uint32_t &out_index);
    /* `count` consecutive slots, each released with free_slot. */
    bool alloc_range(uint32_t count, uint32_t &out_first);
    bool write_descriptor(uint32_t index, const uint32_t *desc_dwords);
    bool free_slot(uint32_t index);

    bool read_descriptor(uint32_t index, uint32_t *out_dwords) const;

    uint32_t clamp_resource_id(uint32_t resource_id) const {
        if (!initialized_ || heap_count_ == 0u)
            return 0u;
        return (resource_id < sentinel_index_) ? resource_id : sentinel_index_;
    }

    uint32_t heap_count() const { return heap_count_; }
    uint32_t sentinel_index() const { return sentinel_index_; }
    uint32_t stride_dwords() const { return stride_dwords_; }
    uint32_t usable_capacity() const { return sentinel_index_; }
    uint32_t allocated_count() const;
    uint64_t gpu_va() const { return gpu_va_; }
    bool is_initialized() const { return initialized_; }

private:
    mutable std::mutex mu_;
    bool initialized_       = false;
    uint32_t *cpu_backing_  = nullptr;
    uint64_t gpu_va_        = 0;
    uint32_t heap_count_    = 0;
    uint32_t sentinel_index_ = 0;
    uint32_t stride_dwords_ = 0;
    std::array<uint32_t, kImageDescDwords> sentinel_ = {};
    std::vector<uint8_t> occupied_;
    std::vector<uint32_t> free_stack_;
    uint32_t allocated_     = 0;
};

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_SURFACE_H */
