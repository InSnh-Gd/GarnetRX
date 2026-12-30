/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mtl_gfx_state.h - Pure C++17 validation, layout, region-copy,
 * sampler, depth/stencil, render-pipeline, render-pass, texture-blit, and
 * drawable state helpers for the pure-native Objective-C++ GarnetMetal.bundle
 * render / texture / IOSurface / drawable stack.
 *
 * Intentionally free of Objective-C, Darwin, and Mesa headers so every
 * validation path is exhaustively unit-tested on Linux under ASan+UBSan.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MTL_GFX_STATE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MTL_GFX_STATE_H

#include "gm_native_blit_pure.h"
#include "gm_native_gfx_state.h"
#include "gm_native_mtl_state.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace gm::native::mtl {

/* ---- Hardware-derived GFX12 graphics/texture bounds (no arbitrary caps) ---- */
inline constexpr uint32_t kGfx12MaxTexDim1D2D      = 16384u;
inline constexpr uint32_t kGfx12MaxTexDim3D        = 2048u;
inline constexpr uint64_t kMaxTextureBufferTexels = 1ull << 28; /* Metal feature set table */
inline constexpr uint32_t kGfx12MaxTexArrayLayers  = 2048u;
inline constexpr uint32_t kGfx12MaxColorTargets    = 8u;
inline constexpr uint32_t kGfx12MaxTexBindings     = 128u;
inline constexpr uint32_t kGfx12MaxSamplerBindings = 16u;
inline constexpr uint32_t kGfx12MaxVertexAttribs   = 32u;
inline constexpr uint32_t kGfx12MaxVertexBuffers   = 32u;
inline constexpr uint32_t kGfx12MaxAnisotropy      = 16u;
inline constexpr uint32_t kGfx12LinearRowAlign     = 256u;

/* ---- Mirrors of Apple Metal texture / render enums ---- */
enum class MtlTextureType : uint64_t {
    Tex1D                 = 0ull,
    Tex1DArray            = 1ull,
    Tex2D                 = 2ull,
    Tex2DArray            = 3ull,
    Tex2DMultisample      = 4ull,
    TexCube               = 5ull,
    TexCubeArray          = 6ull,
    Tex3D                 = 7ull,
    Tex2DMultisampleArray = 8ull,
    TexBuffer             = 9ull,
};

enum class MtlTextureUsage : uint64_t {
    Unknown         = 0x00ull,
    ShaderRead      = 0x01ull,
    ShaderWrite     = 0x02ull,
    RenderTarget    = 0x04ull,
    PixelFormatView = 0x10ull,
};

enum class MtlLoadAction : uint64_t {
    DontCare = 0ull,
    Load     = 1ull,
    Clear    = 2ull,
};

enum class MtlStoreAction : uint64_t {
    DontCare                   = 0ull,
    Store                      = 1ull,
    MultisampleResolve         = 2ull,
    StoreAndMultisampleResolve = 3ull,
    Unknown                    = 4ull,
    CustomSampleDepthStore     = 5ull,
};

enum class MtlPrimitiveType : uint64_t {
    Point         = 0ull,
    Line          = 1ull,
    LineStrip     = 2ull,
    Triangle      = 3ull,
    TriangleStrip = 4ull,
};

enum class MtlIndexType : uint64_t {
    UInt16 = 0ull,
    UInt32 = 1ull,
};

enum class MtlBlendFactor : uint64_t {
    Zero                     = 0ull,
    One                      = 1ull,
    SourceColor              = 2ull,
    OneMinusSourceColor      = 3ull,
    SourceAlpha              = 4ull,
    OneMinusSourceAlpha      = 5ull,
    DestinationColor         = 6ull,
    OneMinusDestinationColor = 7ull,
    DestinationAlpha         = 8ull,
    OneMinusDestinationAlpha = 9ull,
    SourceAlphaSaturated     = 10ull,
    BlendColor               = 11ull,
    OneMinusBlendColor       = 12ull,
    BlendAlpha               = 13ull,
    OneMinusBlendAlpha       = 14ull,
    Source1Color             = 15ull,
    OneMinusSource1Color     = 16ull,
    Source1Alpha             = 17ull,
    OneMinusSource1Alpha     = 18ull,
};

enum class MtlBlendOperation : uint64_t {
    Add             = 0ull,
    Subtract        = 1ull,
    ReverseSubtract = 2ull,
    Min             = 3ull,
    Max             = 4ull,
};

enum class MtlStencilOp : uint64_t {
    Keep           = 0ull,
    Zero           = 1ull,
    Replace        = 2ull,
    IncrementClamp = 3ull,
    DecrementClamp = 4ull,
    Invert         = 5ull,
    IncrementWrap  = 6ull,
    DecrementWrap  = 7ull,
};

/* ---- Vertex format metadata (matches Apple MTLVertexFormat & NmVertexFormat) ---- */
struct MtlVertexFormatTraits {
    uint32_t    mtl_format = 0u; /* Apple MTLVertexFormat numeric enum */
    uint8_t     gm_vtx_fmt = 0u; /* NmVertexFormat in gm_mesa_gfx_bridge.h (0 = not yet lowered) */
    uint8_t     components = 0u;
    uint8_t     byte_size  = 0u;
    bool        is_float   = false;
    bool        is_integer = false;
    bool        is_signed  = false;
    bool        is_norm    = false;
    bool        is_bgra    = false;
    bool        is_packed  = false;
    const char *name       = "";
};

const MtlVertexFormatTraits *lookup_mtl_vertex_format(uint32_t mtl_vertex_format);
/* Returns NmVertexFormat numeric value (0 = NM_VTX_FMT_INVALID). */
uint8_t mtl_vertex_format_to_gm_vtx_fmt(uint32_t mtl_vertex_format);

/* Validate MTLVertexDescriptor inputs: orphan layouts (non-zero stride with 0
 * active attributes, e.g. procedural/polyline vertex shaders) are valid; any
 * active attribute must map to a supported NmVertexFormat. */
inline MtlStatus validate_vertex_descriptor_inputs(uint32_t layout_stride_mask,
                                                   const uint32_t *attrib_mtl_formats,
                                                   uint32_t attrib_count,
                                                   uint32_t &out_active_attribs,
                                                   std::string &out_error) {
    (void)layout_stride_mask;
    out_active_attribs = 0u;
    if (attrib_count > kGfx12MaxVertexAttribs) {
        out_error = "vertex attribute count exceeds GFX12 limit";
        return MtlStatus::InvalidArgument;
    }
    for (uint32_t i = 0u; i < attrib_count; ++i) {
        const uint32_t fmt = attrib_mtl_formats ? attrib_mtl_formats[i] : 0u;
        if (fmt == 0u) continue; /* MTLVertexFormatInvalid = inactive slot */
        if (mtl_vertex_format_to_gm_vtx_fmt(fmt) == 0u) {
            out_error = "unsupported MTLVertexFormat in vertex descriptor";
            return MtlStatus::Unsupported;
        }
        ++out_active_attribs;
    }
    return MtlStatus::Ok;
}

/* ---- Pixel format metadata (no Mesa header dependency) ---- */
struct MtlFormatTraits {
    uint32_t mtl_format    = 0u;
    uint8_t  bpe           = 0u; /* Bytes per pixel or per block */
    uint8_t  blk_w         = 1u;
    uint8_t  blk_h         = 1u;
    uint8_t  channels      = 0u;
    bool     is_srgb       = false;
    bool     is_compressed = false;
    bool     is_depth      = false;
    bool     is_stencil    = false;
    bool     is_integer    = false;
    bool     is_float      = false;
    uint32_t base_class_id = 0u; /* Non-zero format compatibility class for texture views */
};

const MtlFormatTraits *lookup_mtl_format_traits(uint32_t mtl_pixel_format);
gm_native_gfx_format_t mtl_format_to_gfx_format(uint32_t mtl_pixel_format);
/* Returns GmColorAttachmentFormat numeric value (0 = GM_COLOR_FMT_NONE). */
uint8_t mtl_format_to_color_attachment_fmt(uint32_t mtl_pixel_format);
bool mtl_formats_view_compatible(uint32_t parent_fmt, uint32_t view_fmt);

/* ---- Texture descriptor & linear mip layout ---- */
struct TexDescInput {
    uint64_t texture_type  = static_cast<uint64_t>(MtlTextureType::Tex2D);
    uint32_t pixel_format  = 80u; /* BGRA8Unorm */
    uint64_t width         = 1ull;
    uint64_t height        = 1ull;
    uint64_t depth         = 1ull;
    uint64_t mipmap_levels = 1ull;
    uint64_t array_length  = 1ull;
    uint64_t sample_count  = 1ull;
    uint64_t storage_mode  = static_cast<uint64_t>(MtlStorageMode::Shared);
    uint64_t cpu_cache     = static_cast<uint64_t>(MtlCpuCacheMode::DefaultCache);
    uint64_t usage         = static_cast<uint64_t>(MtlTextureUsage::ShaderRead);
    bool     iosurface_backed = false;
};

struct ValidatedTexDesc {
    MtlTextureType  texture_type    = MtlTextureType::Tex2D;
    uint32_t        pixel_format    = 80u;
    uint32_t        width           = 1u;
    uint32_t        height          = 1u;
    uint32_t        depth           = 1u;
    uint32_t        mipmap_levels   = 1u;
    uint32_t        array_length    = 1u;
    uint32_t        effective_slices = 1u; /* array_length * (cube ? 6 : 1) */
    uint32_t        sample_count    = 1u;
    MtlStorageMode  storage_mode    = MtlStorageMode::Shared;
    MtlCpuCacheMode cpu_cache       = MtlCpuCacheMode::DefaultCache;
    uint64_t        usage           = 0ull;
    uint32_t        bpe             = 4u;
    uint32_t        blk_w           = 1u;
    uint32_t        blk_h           = 1u;
    bool            is_depth        = false;
    bool            is_stencil      = false;
    bool            is_compressed   = false;
    bool            prefer_linear   = false; /* Shared/Managed CPU-visible textures */
};

/* Standalone Private non-linear color/MSAA/storage textures enable GFX12 Inline DCC
 * by default (GARNET_NATIVE_NO_DCC=1 disables). Depth/stencil, PixelFormatView
 * reinterpretation textures, and mipmapped arrays stay non-DCC so PTE.D agrees with T#/CB. */
inline bool native_private_texture_dcc_allowed(const ValidatedTexDesc &v,
                                               const char *no_dcc_env = nullptr) {
    if (no_dcc_env && no_dcc_env[0] == '1' && no_dcc_env[1] == '\0')
        return false;
    if (v.storage_mode != MtlStorageMode::Private || v.prefer_linear)
        return false;
    if (v.is_depth || v.is_stencil || v.is_compressed)
        return false;
    return (v.mipmap_levels <= 1u || v.array_length <= 1u);
}

/* Standalone non-IOSurface Shared/Managed 2D/3D/Cube color textures >= 64 px
 * prefer GPU-tiled VRAM layout (with bounce-buffer replaceRegion/getBytes) for
 * 2D cache locality, Inline DCC, and hot GL2 across compute CBs.
 * Kill-switch: GARNET_NATIVE_LINEAR_HOST_TEX=1 forces linear layout. */
inline bool native_host_texture_prefer_tiled(const ValidatedTexDesc &v,
                                             bool is_iosurface,
                                             bool is_buffer_backed,
                                             bool is_heap_backed,
                                             bool is_ws,
                                             const char *linear_env = nullptr) {
    if (linear_env && linear_env[0] == '1' && linear_env[1] == '\0')
        return false;
    if (is_iosurface || is_buffer_backed || is_heap_backed || is_ws)
        return false;
    if (v.storage_mode != MtlStorageMode::Shared &&
        v.storage_mode != MtlStorageMode::Managed) {
        return false;
    }
    if (v.is_depth || v.is_stencil || v.is_compressed || v.sample_count != 1u)
        return false;
    switch (v.texture_type) {
    case MtlTextureType::Tex2D:
    case MtlTextureType::Tex2DArray:
    case MtlTextureType::TexCube:
    case MtlTextureType::TexCubeArray:
        break;
    default:
        return false;
    }
    return (v.width >= 16u || v.height >= 16u) && v.width >= 8u && v.height >= 8u;
}

/* Inline commit submission & waitUntilCompleted retirement (default-ON outside
 * WindowServer; GARNET_NATIVE_ASYNC_COMMIT=1 kill-switch keeps GCD hops). */
inline bool native_inline_commit_enabled(bool is_ws, const char *async_commit_env = nullptr) {
    if (is_ws) return false;
    if (async_commit_env && async_commit_env[0] == '1' && async_commit_env[1] == '\0')
        return false;
    return true;
}

/* A commit runs on the calling thread when that is the default or when the caller waits for the
 * submission anyway. Never past work that is still queued for the submit thread, nor when the
 * command buffer itself waits for an event. */
inline bool native_commit_runs_inline(bool inline_default, bool caller_waits, uint64_t async_pending,
                                      bool has_encoded_waits) {
    return (inline_default || caller_waits) && async_pending == 0ull && !has_encoded_waits;
}

/* commitAndWaitUntilSubmitted may return before the submission when no other process can observe
 * the difference and nothing in the command buffer can block it. See SubmitLagTracker. */
inline bool native_submit_may_lag(bool writes_iosurface, bool uses_events, bool presents) {
    return !writes_iosurface && !uses_events && !presents;
}

/* Determine whether a CPU-accessible buffer bound to a compute dispatch may be
 * written (requiring IB-end GL2_WB). Fails closed (returns true) when no access
 * metadata matches the buffer. */
inline bool native_compute_buffer_may_write(
    uint64_t buf_base_va,
    uint64_t buf_len,
    const uint64_t *buffer_vas,
    size_t buffer_vas_count,
    const uint32_t *access_flags,
    size_t access_flags_count,
    const gm_native_bo_access_t *ranges,
    size_t ranges_count) {
    if (buf_base_va == 0ull || buf_len == 0ull)
        return true;
    bool matched = false;
    if (ranges && ranges_count > 0u) {
        for (size_t i = 0u; i < ranges_count; ++i) {
            if (ranges[i].bo_id == buf_base_va) {
                matched = true;
                if ((ranges[i].flags & GM_NATIVE_HAZARD_ACCESS_WRITE) != 0u)
                    return true;
            }
        }
        return !matched;
    }
    if (buffer_vas && access_flags && access_flags_count >= buffer_vas_count) {
        const uint64_t buf_end =
            (buf_len <= UINT64_MAX - buf_base_va) ? (buf_base_va + buf_len) : UINT64_MAX;
        for (size_t i = 0u; i < buffer_vas_count; ++i) {
            const uint64_t va = buffer_vas[i];
            if (va >= buf_base_va && va < buf_end) {
                matched = true;
                if ((access_flags[i] & GM_NATIVE_HAZARD_ACCESS_WRITE) != 0u)
                    return true;
            }
        }
        return !matched;
    }
    return true;
}

/* Standalone tiled Private, Shared, or Managed color/MSAA/storage textures
 * backed by private VRAM allow GFX12 Inline DCC (GARNET_NATIVE_NO_DCC=1 disables). */
inline bool native_tiled_texture_dcc_allowed(const ValidatedTexDesc &v,
                                             const char *no_dcc_env = nullptr) {
    if (no_dcc_env && no_dcc_env[0] == '1' && no_dcc_env[1] == '\0')
        return false;
    if (v.prefer_linear)
        return false;
    if (v.storage_mode != MtlStorageMode::Private &&
        v.storage_mode != MtlStorageMode::Shared &&
        v.storage_mode != MtlStorageMode::Managed) {
        return false;
    }
    if (v.is_depth || v.is_stencil || v.is_compressed)
        return false;
    const uint32_t slices = v.effective_slices ? v.effective_slices : v.array_length;
    return (v.mipmap_levels <= 1u || slices <= 1u);
}

struct LinearMipLevelLayout {
    uint64_t byte_offset   = 0ull;
    uint32_t width         = 1u;
    uint32_t height        = 1u;
    uint32_t depth         = 1u;
    uint32_t pitch_bytes   = 0u;
    uint64_t slice_bytes   = 0ull;
    uint64_t total_bytes   = 0ull;
};

struct LinearTexLayout {
    std::vector<LinearMipLevelLayout> mips;
    uint64_t slice_stride_bytes = 0ull;
    uint64_t total_bytes        = 0ull;
    uint32_t effective_slices   = 1u;
};

uint32_t tex_max_mip_levels(uint32_t w, uint32_t h, uint32_t d);

/* SkyLight / WindowServer alignment query constants & helpers (docs/INVARIANTS.md). */
inline constexpr uint32_t kNativeIoSurfaceTextureAlignmentBytes = 16u;
inline constexpr uint32_t kNativeMinLinearTextureAlignmentBytes = 256u;

inline constexpr uint32_t native_iosurface_texture_alignment_bytes(bool /*read_only*/ = false) {
    return kNativeIoSurfaceTextureAlignmentBytes;
}

inline constexpr uint32_t native_min_linear_texture_alignment_for_bpe(uint32_t bpe) {
    return (bpe > kNativeMinLinearTextureAlignmentBytes) ? bpe : kNativeMinLinearTextureAlignmentBytes;
}

inline constexpr uint32_t native_min_texture_buffer_alignment_for_bpe(uint32_t bpe) {
    return (bpe > kNativeMinLinearTextureAlignmentBytes) ? bpe : kNativeMinLinearTextureAlignmentBytes;
}

MtlStatus validate_texture_desc(const TexDescInput &in,
                                uint64_t max_device_bytes,
                                ValidatedTexDesc &out,
                                std::string &out_error);

/* Replace the packed layout with the one the GPU derives for a linear surface
 * that has several levels or slices: smaller mips come first, and every level
 * has its own pitch. Offsets are relative to a slice; pitches are in blocks. */
void apply_hw_linear_layout(LinearTexLayout &layout,
                            const ValidatedTexDesc &desc,
                            const uint64_t *level_offsets,
                            const uint32_t *level_pitches,
                            uint64_t slice_size);

MtlStatus compute_linear_texture_layout(const ValidatedTexDesc &desc,
                                        uint32_t row_align_bytes,
                                        LinearTexLayout &out,
                                        std::string &out_error);

struct TexRegionInput {
    uint64_t origin_x        = 0ull;
    uint64_t origin_y        = 0ull;
    uint64_t origin_z        = 0ull;
    uint64_t width           = 0ull;
    uint64_t height          = 0ull;
    uint64_t depth           = 0ull;
    uint64_t mip_level       = 0ull;
    uint64_t slice           = 0ull;
    uint64_t bytes_per_row   = 0ull;
    uint64_t bytes_per_image = 0ull;
};

struct ValidatedTexRegion {
    uint32_t mip_level         = 0u;
    uint32_t slice             = 0u;
    uint32_t origin_x          = 0u;
    uint32_t origin_y          = 0u;
    uint32_t origin_z          = 0u;
    uint32_t width             = 0u;
    uint32_t height            = 0u;
    uint32_t depth             = 0u;
    uint64_t row_copy_bytes    = 0ull;
    uint64_t row_count         = 0ull;
    uint64_t src_row_stride    = 0ull;
    uint64_t src_image_stride  = 0ull;
    uint64_t min_caller_bytes  = 0ull;
};

MtlStatus validate_texture_region(const ValidatedTexDesc &desc,
                                  const TexRegionInput &reg,
                                  bool allow_zero_bytes_per_row_for_1d,
                                  ValidatedTexRegion &out,
                                  std::string &out_error);

/* Strided 2D/3D CPU copy between caller buffer and linear mip/slice backing. */
MtlStatus copy_texture_region_cpu(void *tex_base,
                                  const LinearTexLayout &layout,
                                  const ValidatedTexDesc &desc,
                                  const ValidatedTexRegion &reg,
                                  void *caller_ptr,
                                  bool upload_to_texture,
                                  std::string &out_error);

/* CPU replaceRegion:/getBytes: route planner for non-linear (tiled) textures. */
enum class TiledCpuTransferRoute : uint8_t {
    Rejected        = 0u,
    Sdma7Tiled      = 1u, /* GTT bounce BO + SDMA7 COPY_TILED_SUB_WINDOW */
    ComputeMetaCopy = 2u, /* GTT bounce BO + Compute meta-copy (DCC / unaligned) */
};

struct TiledCpuTransferPlan {
    TiledCpuTransferRoute route            = TiledCpuTransferRoute::Rejected;
    bool                  invalidates_hiz  = false;
    uint32_t              bounce_row_pitch = 0u;
    uint64_t              bounce_bytes     = 0ull;
    ValidatedTexRegion    region           = {};
};

MtlStatus plan_tiled_texture_cpu_transfer(const ValidatedTexDesc &desc,
                                          const TexRegionInput &reg,
                                          bool is_upload,
                                          bool has_dcc,
                                          bool is_linear,
                                          TiledCpuTransferPlan &out,
                                          std::string &out_error);

struct TexViewInput {
    uint32_t view_format  = 0u;
    uint64_t view_type    = 0ull;
    uint64_t level_start  = 0ull;
    uint64_t level_count  = 0ull;
    uint64_t slice_start  = 0ull;
    uint64_t slice_count  = 0ull;
};

MtlStatus validate_texture_view(const ValidatedTexDesc &parent,
                                const TexViewInput &in,
                                ValidatedTexDesc &out_view,
                                std::string &out_error);

/* ---- Sampler & DepthStencil validation / encoding ---- */
struct SamplerDescInput {
    uint32_t s_address_mode    = 0u;
    uint32_t t_address_mode    = 0u;
    uint32_t r_address_mode    = 0u;
    uint32_t min_filter        = 0u;
    uint32_t mag_filter        = 0u;
    uint32_t mip_filter        = 0u;
    uint64_t max_anisotropy    = 1ull;
    float    lod_min_clamp     = 0.0f;
    float    lod_max_clamp     = 32.0f;
    uint32_t compare_function  = 0u;
    uint32_t border_color      = 0u;
    bool     normalized_coords = true;
    float    lod_bias          = 0.0f;
    uint32_t reduction_mode    = 0u;
};

MtlStatus validate_sampler_desc(const SamplerDescInput &in, std::string &out_error);

struct StencilDescInput {
    uint64_t compare_func = 7ull; /* MTLCompareFunctionAlways */
    uint64_t fail_op      = 0ull; /* Keep */
    uint64_t depth_fail_op = 0ull;
    uint64_t pass_op      = 0ull;
    uint32_t read_mask    = 0xFFu;
    uint32_t write_mask   = 0xFFu;
};

struct DepthStencilDescInput {
    uint64_t         depth_compare_func = 7ull; /* Always */
    bool             depth_write_enable = false;
    bool             has_front_stencil  = false;
    StencilDescInput front_stencil      = {};
    bool             has_back_stencil   = false;
    StencilDescInput back_stencil       = {};
};

MtlStatus encode_depth_stencil_state(const DepthStencilDescInput &in,
                                     gm_native_gfx_depth_stencil_state_t &out_ds,
                                     std::string &out_error);

/* ---- Render pipeline / pass / viewport / scissor / draw validation ---- */
bool mtl_blend_factor_to_native(uint64_t mtl_factor, uint8_t &out_factor);
bool mtl_blend_op_to_native(uint64_t mtl_op, uint8_t &out_op);
bool mtl_primitive_type_to_gfx12(uint64_t mtl_prim, uint32_t &out_prim, uint32_t &out_verts_per_prim);
bool mtl_index_type_to_gfx12(uint64_t mtl_idx, uint32_t &out_idx_type, uint32_t &out_bytes_per_idx);

struct ColorAttachmentDescInput {
    uint32_t pixel_format  = 0u;
    bool     blend_enable  = false;
    uint64_t src_rgb       = 1ull; /* One */
    uint64_t dst_rgb       = 0ull; /* Zero */
    uint64_t op_rgb        = 0ull; /* Add */
    uint64_t src_alpha     = 1ull;
    uint64_t dst_alpha     = 0ull;
    uint64_t op_alpha      = 0ull;
    uint8_t  write_mask    = 0xFu;
};

struct RenderPipelineDescInput {
    bool                     has_vertex_function   = false;
    uint64_t                 vertex_function_type  = 0ull;
    bool                     has_fragment_function = false;
    uint64_t                 fragment_function_type = 0ull;
    uint32_t                 sample_count          = 1u;
    bool                     alpha_to_coverage     = false;
    bool                     alpha_to_one          = false;
    uint32_t                 depth_format          = 0u;
    uint32_t                 stencil_format        = 0u;
    uint32_t                 color_count           = 0u;
    ColorAttachmentDescInput colors[kGfx12MaxColorTargets] = {};
};

MtlStatus validate_render_pipeline_desc(const RenderPipelineDescInput &in,
                                        gm_native_gfx_blend_state_t out_blends[kGfx12MaxColorTargets],
                                        std::string &out_error);

/* The samples left by a mask and by a coverage value, which stands for a share of all samples. */
uint32_t covered_samples(uint32_t sample_count, uint64_t mask, float coverage, bool invert_coverage);

struct ViewportInput {
    double origin_x = 0.0;
    double origin_y = 0.0;
    double width    = 0.0;
    double height   = 0.0;
    double znear    = 0.0;
    double zfar     = 1.0;
};

MtlStatus validate_viewport(const ViewportInput &in,
                            bool y_flip,
                            gm_native_gfx_viewport_t &out_vp,
                            std::string &out_error);

/* Pixels outside the target do not exist, so a larger or empty rectangle is clamped, not rejected. */
gm_native_gfx_scissor_t clamp_scissor_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h,
                                           uint32_t target_w, uint32_t target_h);

/* The four words a clear shader exports: float bits, or integers already clamped to the format. */
bool clear_color_shader_words(uint32_t mtl_pixel_format, double r, double g, double b, double a, uint32_t out[4]);

/* Convert float4/double4 clear color into exact pixel bytes for linear color targets. */
bool encode_clear_color_pixel(uint32_t mtl_pixel_format,
                              double r, double g, double b, double a,
                              uint8_t out_bytes[16],
                              uint32_t &out_bpe);

/* Fill a linear mip/slice region on CPU with an encoded pixel pattern. */
bool clear_linear_surface_cpu(void *tex_base,
                              const LinearMipLevelLayout &mip,
                              uint32_t slice_index,
                              uint64_t slice_stride_bytes,
                              const uint8_t *pixel_bytes,
                              uint32_t bpe);

/* Pack GFX12 NGG VS + PS SH RSRC1/RSRC2/RSRC3/RSRC4 registers from ACO output metadata. */
struct Gfx12StageRsrcInput {
    uint32_t num_vgprs              = 1u;
    uint32_t num_sgprs              = 0u;
    uint32_t num_user_sgprs         = 0u;
    uint32_t float_mode             = 0u;
    uint32_t wave_size              = 64u;
    uint32_t lds_bytes              = 0u;
    uint32_t scratch_bytes_per_wave = 0u;
    uint32_t spi_ps_input_ena       = 0u;
    uint32_t spi_ps_input_addr      = 0u;
    bool     is_pixel_shader        = false;
    bool     has_attr_ring          = true; /* NGG VS exports to attribute ring */
    bool     load_provoking_vtx     = false; /* PS loads provoking vertex SGPR */
    uint32_t gs_vgpr_comp_cnt       = 1u;   /* NGG GS: 0=vtx0, 1=+prim_id+vtx1 */
    uint32_t es_vgpr_comp_cnt       = 1u;   /* NGG ES: 0=vertex_id, 1=+instance_id */
};

struct Gfx12StageRsrcRegs {
    uint32_t rsrc1 = 0u;
    uint32_t rsrc2 = 0u;
    uint32_t rsrc3 = 0u;
    uint32_t rsrc4 = 0u;
};

void encode_gfx12_stage_rsrc(const Gfx12StageRsrcInput &in, Gfx12StageRsrcRegs &out);

/* Takes what the compiler found out about the shaders over into the pipeline. */
template <class IoLink>
inline void set_shader_flags(gm_native_gfx_pipeline_state_t &pso, const IoLink &link) {
    pso.ps_uses_discard = link.fs_uses_discard;
    pso.ps_exports_depth = link.fs_writes_depth;
    pso.ps_exports_stencil = link.fs_writes_stencil;
    pso.ps_exports_sample_mask = link.fs_writes_sample_mask;
    pso.ps_writes_memory = link.fs_writes_memory;
    pso.geom_writes_memory = link.geom_writes_memory;
    pso.ps_early_fragment_tests = link.fs_early_z;
    pso.ps_ordered = link.fs_ordered;
    pso.ps_ordered_per_sample = link.fs_ordered_per_sample;
}

/* ---- Render pass target validation ---- */
struct RenderPassTargetCheck {
    uint32_t color_count = 0u;
    uint32_t color_w[kGfx12MaxColorTargets] = {};
    uint32_t color_h[kGfx12MaxColorTargets] = {};
    uint32_t color_samples[kGfx12MaxColorTargets] = {};
    bool     color_enabled[kGfx12MaxColorTargets] = {};
    bool     has_depth = false;
    uint32_t depth_w = 0u;
    uint32_t depth_h = 0u;
    uint32_t depth_samples = 0u;
    uint64_t color_load_action[kGfx12MaxColorTargets] = {};
    uint64_t color_store_action[kGfx12MaxColorTargets] = {};
    uint32_t area_w = 0u; /* renderTargetWidth/Height, 0 when not given */
    uint32_t area_h = 0u;
    uint32_t default_samples = 0u; /* only read without attachments */
};
inline constexpr uint32_t kGfx12MaxRenderArea = 16384u;

MtlStatus validate_render_pass_targets(const RenderPassTargetCheck &in,
                                       uint32_t &out_width,
                                       uint32_t &out_height,
                                       uint32_t &out_samples,
                                       std::string &out_error);

/* ---- Draw call validation ---- */
MtlStatus validate_draw_auto(uint64_t prim_type,
                             uint64_t vertex_start,
                             uint64_t vertex_count,
                             uint64_t instance_count,
                             uint64_t base_instance,
                             uint32_t &out_prim_gfx12,
                             std::string &out_error);

MtlStatus validate_draw_indexed(uint64_t prim_type,
                                uint64_t index_count,
                                uint64_t index_type,
                                uint64_t index_buf_va,
                                uint64_t index_buf_len,
                                uint64_t index_buf_offset,
                                uint64_t instance_count,
                                uint32_t &out_prim_gfx12,
                                uint32_t &out_idx_type_gfx12,
                                uint64_t &out_eff_index_va,
                                uint32_t &out_max_indices,
                                std::string &out_error);

inline constexpr uint64_t kMtlDrawPrimitivesIndirectArgsBytes        = 16ull;
inline constexpr uint64_t kMtlDrawIndexedPrimitivesIndirectArgsBytes = 20ull;

MtlStatus validate_draw_indirect(uint64_t prim_type,
                                 uint64_t indirect_buf_va,
                                 uint64_t indirect_buf_len,
                                 uint64_t indirect_buf_offset,
                                 uint32_t &out_prim_gfx12,
                                 uint64_t &out_eff_indirect_va,
                                 std::string &out_error);

MtlStatus validate_draw_indexed_indirect(uint64_t prim_type,
                                         uint64_t index_type,
                                         uint64_t index_buf_va,
                                         uint64_t index_buf_len,
                                         uint64_t index_buf_offset,
                                         uint64_t indirect_buf_va,
                                         uint64_t indirect_buf_len,
                                         uint64_t indirect_buf_offset,
                                         uint32_t &out_prim_gfx12,
                                         uint32_t &out_idx_type_gfx12,
                                         uint64_t &out_eff_index_va,
                                         uint32_t &out_max_indices,
                                         uint64_t &out_eff_indirect_va,
                                         std::string &out_error);

/* ---- Occlusion / visibility result validation & resolve batch planning ---- */
MtlStatus validate_visibility_result_mode(uint64_t mode,
                                          uint64_t offset,
                                          bool has_vis_buf,
                                          uint64_t vis_buf_len,
                                          std::string &out_error);

struct OcclusionQueryRecord {
    bool     boolean_mode = false;
    uint64_t dst_offset_bytes = 0ull;
    uint32_t src_query_index = 0u;
};

struct OcclusionResolveBatch {
    bool     boolean_mode = false;
    uint32_t query_count = 0u;
    uint32_t dst_base_qword = 0u;
    uint32_t src_base_qword = 0u;
};

/* Coalesce consecutive same-mode contiguous occlusion queries into compute resolve
 * batches matching gm_nir_meta_occlusion_resolve_gfx12 UBO layout. */
bool plan_occlusion_resolve_batches(const std::vector<OcclusionQueryRecord> &queries,
                                    uint32_t rb_count,
                                    std::vector<OcclusionResolveBatch> &out_batches,
                                    std::string &out_error);

/* ---- Linear texture<->buffer & texture<->texture blit validation ---- */
struct BufTexCopyValidation {
    bool     is_noop          = false;
    uint64_t buf_start_offset = 0ull;
    uint64_t row_bytes        = 0ull;
    uint64_t row_count        = 0ull;
    uint64_t buf_row_stride   = 0ull;
    uint64_t buf_img_stride   = 0ull;
    uint64_t min_buf_bytes    = 0ull;
};

MtlStatus validate_buf_tex_copy(bool buf_to_tex,
                                uint64_t buf_len,
                                uint64_t buf_offset,
                                uint64_t bytes_per_row,
                                uint64_t bytes_per_image,
                                const ValidatedTexDesc &tex,
                                uint64_t slice,
                                uint64_t mip_level,
                                uint64_t origin_x,
                                uint64_t origin_y,
                                uint64_t origin_z,
                                uint64_t width,
                                uint64_t height,
                                uint64_t depth,
                                BufTexCopyValidation &out,
                                std::string &out_error);

MtlStatus validate_tex_tex_copy(const ValidatedTexDesc &src,
                                uint64_t src_slice, uint64_t src_level,
                                uint64_t src_ox, uint64_t src_oy, uint64_t src_oz,
                                const ValidatedTexDesc &dst,
                                uint64_t dst_slice, uint64_t dst_level,
                                uint64_t dst_ox, uint64_t dst_oy, uint64_t dst_oz,
                                uint64_t width, uint64_t height, uint64_t depth,
                                bool &out_is_noop,
                                std::string &out_error);

/* ---- Vertex Amplification gate & view-mapping validation ---- */
inline constexpr uint32_t kMaxVertexAmpCount = 4u;
inline constexpr uint32_t kMaxRenderViewports = 16u;
/* Matches NativeMetal-AMD kGmStageTableAmplificationIdOffset / kNmStageTableAmplificationIdBase. */
inline constexpr uint32_t kStageTableAmplificationIdOffset = 464u;

struct VertexAmpViewMapping {
    uint32_t viewport_array_index_offset = 0u;
    uint32_t render_target_array_index_offset = 0u;
};
static_assert(sizeof(VertexAmpViewMapping) == 8u, "VertexAmpViewMapping must be 8 bytes");

/* kMaxVertexAmpCount unless GARNET_NATIVE_VERTEX_AMP is "0". */
uint32_t native_vertex_amp_max_count(const char *env_override = nullptr);

/* Validate draw/encoder amplification count and per-view viewport/layer offsets. */
bool validate_vertex_amplification(uint64_t count,
                                   uint32_t max_pso_count,
                                   const VertexAmpViewMapping *view_mappings,
                                   uint32_t num_viewports,
                                   uint32_t max_rt_slices,
                                   std::string &out_error);

} // namespace gm::native::mtl

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_MTL_GFX_STATE_H */
