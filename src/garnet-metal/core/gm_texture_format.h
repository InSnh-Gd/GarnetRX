/*
 * gm_texture_format.h - Metal-to-Vulkan pixel/depth/stencil format table,
 * integer clear clamping, texture descriptor/view/swizzle validation, plane geometry,
 * image layout transition masks, and Host Image Copy (HIC) bounds guards.
 */
#ifndef GARNET_METAL_CORE_GM_TEXTURE_FORMAT_H
#define GARNET_METAL_CORE_GM_TEXTURE_FORMAT_H

#include "gm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Metal texture types (matching MTLTextureType). */
enum {
    GM_TEX_1D         = 0u,
    GM_TEX_1D_ARRAY   = 1u,
    GM_TEX_2D         = 2u,
    GM_TEX_2D_ARRAY   = 3u,
    GM_TEX_2D_MS      = 4u,
    GM_TEX_CUBE       = 5u,
    GM_TEX_CUBE_ARRAY = 6u,
    GM_TEX_3D         = 7u,
    GM_TEX_2D_MS_ARR  = 8u,
    GM_TEX_BUFFER     = 9u,
};

/* Metal pixel format numeric values (subset + full RDNA4 supported set). */
enum {
    GM_PF_INVALID               = 0u,
    GM_PF_A8Unorm               = 1u,
    GM_PF_R8Unorm               = 10u,
    GM_PF_R8Unorm_sRGB          = 11u,
    GM_PF_R8Snorm               = 12u,
    GM_PF_R8Uint                = 13u,
    GM_PF_R8Sint                = 14u,
    GM_PF_R16Unorm              = 20u,
    GM_PF_R16Snorm              = 22u,
    GM_PF_R16Uint               = 23u,
    GM_PF_R16Sint               = 24u,
    GM_PF_R16Float              = 25u,
    GM_PF_RG8Unorm              = 30u,
    GM_PF_RG8Unorm_sRGB         = 31u,
    GM_PF_RG8Snorm              = 32u,
    GM_PF_RG8Uint               = 33u,
    GM_PF_RG8Sint               = 34u,
    GM_PF_R32Uint               = 53u,
    GM_PF_R32Sint               = 54u,
    GM_PF_R32Float              = 55u,
    GM_PF_RG16Unorm             = 60u,
    GM_PF_RG16Snorm             = 62u,
    GM_PF_RG16Uint              = 63u,
    GM_PF_RG16Sint              = 64u,
    GM_PF_RG16Float             = 65u,
    GM_PF_RGBA8Unorm            = 70u,
    GM_PF_RGBA8Unorm_sRGB       = 71u,
    GM_PF_RGBA8Snorm            = 72u,
    GM_PF_RGBA8Uint             = 73u,
    GM_PF_RGBA8Sint             = 74u,
    GM_PF_BGRA8Unorm            = 80u,
    GM_PF_BGRA8Unorm_sRGB       = 81u,
    GM_PF_RGB10A2Unorm          = 90u,
    GM_PF_RGB10A2Uint           = 91u,
    GM_PF_RG11B10Float          = 92u,
    GM_PF_RGB9E5Float           = 93u,
    GM_PF_BGR10A2Unorm          = 94u,
    GM_PF_RG32Uint              = 103u,
    GM_PF_RG32Sint              = 104u,
    GM_PF_RG32Float             = 105u,
    GM_PF_RGBA16Unorm           = 110u,
    GM_PF_RGBA16Snorm           = 112u,
    GM_PF_RGBA16Uint            = 113u,
    GM_PF_RGBA16Sint            = 114u,
    GM_PF_RGBA16Float           = 115u,
    GM_PF_RGBA32Uint            = 123u,
    GM_PF_RGBA32Sint            = 124u,
    GM_PF_RGBA32Float           = 125u,
    GM_PF_BC1_RGBA              = 130u,
    GM_PF_BC1_RGBA_sRGB         = 131u,
    GM_PF_BC2_RGBA              = 132u,
    GM_PF_BC2_RGBA_sRGB         = 133u,
    GM_PF_BC3_RGBA              = 134u,
    GM_PF_BC3_RGBA_sRGB         = 135u,
    GM_PF_BC4_RUnorm            = 140u,
    GM_PF_BC4_RSnorm            = 141u,
    GM_PF_BC5_RGUnorm           = 142u,
    GM_PF_BC5_RGSnorm           = 143u,
    GM_PF_BC6H_RGBFloat         = 150u,
    GM_PF_BC6H_RGBUfloat        = 151u,
    GM_PF_BC7_RGBAUnorm         = 152u,
    GM_PF_BC7_RGBAUnorm_sRGB    = 153u,
    GM_PF_GBGR422               = 240u,
    GM_PF_BGRG422               = 241u,
    GM_PF_Depth16Unorm          = 250u,
    GM_PF_Depth32Float          = 252u,
    GM_PF_Stencil8              = 253u,
    GM_PF_Depth24Unorm_Stencil8 = 255u,
    GM_PF_Depth32Float_Stencil8 = 260u,
    GM_PF_X32_Stencil8          = 261u,
    GM_PF_BGRA10_XR             = 552u,
    GM_PF_BGRA10_XR_sRGB        = 553u,
    GM_PF_BGR10_XR              = 554u,
    GM_PF_BGR10_XR_sRGB         = 555u,
};

typedef enum {
    GM_FMT_KIND_NONE    = 0,
    GM_FMT_KIND_UNORM   = 1,
    GM_FMT_KIND_SNORM   = 2,
    GM_FMT_KIND_FLOAT   = 3,
    GM_FMT_KIND_UINT    = 4,
    GM_FMT_KIND_SINT    = 5,
    GM_FMT_KIND_DEPTH   = 6,
    GM_FMT_KIND_STENCIL = 7,
    GM_FMT_KIND_DS      = 8,
    GM_FMT_KIND_BC      = 9,
} gm_fmt_kind_t;

typedef struct {
    uint32_t           mtl_fmt;
    VkFormat           vk_fmt;
    VkFormat           srgb_partner;    /* Partner UNORM/sRGB format for DCC format lists, or UNDEFINED */
    VkFormat           storage_vk_fmt;  /* Compatible storage format */
    uint8_t            bytes_per_block; /* Bytes per pixel (or per 4x4 BC block) */
    uint8_t            block_dim;       /* 1 for uncompressed, 4 for BC */
    uint8_t            channels;
    uint8_t            bits_per_channel;
    gm_fmt_kind_t      kind;
    bool               is_srgb;
    VkImageAspectFlags view_aspect;
    VkImageAspectFlags barrier_aspect;
    VkImageAspectFlags copy_aspect;
} gm_fmt_info_t;

typedef struct {
    uint32_t texture_type;
    uint32_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mipmap_level_count;
    uint32_t sample_count;
    uint32_t array_length;
    uint32_t usage;
} gm_tex_desc_t;

typedef struct {
    VkPipelineStageFlags src_stage;
    VkAccessFlags        src_access;
    VkPipelineStageFlags dst_stage;
    VkAccessFlags        dst_access;
} gm_layout_barrier_t;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint64_t bytes_per_row;
    uint64_t offset;
    uint64_t total_bytes;
    uint32_t bytes_per_element;
    uint32_t texture_width;
    uint32_t texture_height;
} gm_plane_geom_t;

/* Format lookup and classification. */
const gm_fmt_info_t *gm_fmt_lookup(uint32_t mtl_pixel_format);
const gm_fmt_info_t *gm_fmt_image_lookup(uint32_t mtl_pixel_format, bool native_a8, bool pixel_format_view);
const gm_fmt_info_t *gm_fmt_color_view_lookup(uint32_t base_fmt, VkFormat base_vk_fmt,
                                            uint32_t view_fmt);
bool                 gm_fmt_is_depth(uint32_t mtl_pixel_format);
bool                 gm_fmt_is_stencil(uint32_t mtl_pixel_format);
bool                 gm_fmt_is_depth_stencil(uint32_t mtl_pixel_format);
bool                 gm_fmt_is_422(uint32_t mtl_pixel_format);
bool                 gm_fmt_view_compatible(uint32_t base_fmt, uint32_t view_fmt);
uint32_t             gm_tex_copy_bpp(VkFormat vk_fmt, uint32_t raw_bpp, VkImageAspectFlags copy_aspect);
VkImageAspectFlags   gm_tex_blit_copy_aspect(uint32_t mtl_pixel_format,
                                             VkImageAspectFlags fmt_copy_aspect,
                                             bool opt_depth,
                                             bool opt_stencil);

/* Integer render target clear saturation & color write-mask mapping. */
bool     gm_intfmt_clear_value(uint32_t mtl_pixel_format, const double rgba[4], VkClearColorValue *out);
uint32_t gm_intfmt_write_mask(uint32_t mtl_write_mask, uint8_t channels);

/* Depth/stencil enum conversions and MSAA sample validation. */
VkCompareOp   gm_depth_compare_op(uint32_t mtl_compare_fn);
VkStencilOp   gm_stencil_op(uint32_t mtl_stencil_op);
bool          gm_msaa_sample_count_valid(uint32_t samples, uint32_t device_sample_mask, uint32_t tex_type);
VkAttachmentStoreOp gm_store_action_vk(uint32_t mtl_store_action, bool has_resolve);

/* Texture descriptor, view, swizzle, and linear-over-buffer validation. */
uint32_t gm_tex_max_mip_levels(uint32_t w, uint32_t h, uint32_t d);
bool     gm_tex_validate_desc(const gm_tex_desc_t *desc, uint32_t max_dim_2d,
                              uint32_t max_dim_3d, uint32_t max_layers,
                              uint32_t device_sample_mask);
bool     gm_tex_validate_view(const gm_tex_desc_t *parent,
                              uint32_t view_fmt, uint32_t view_type,
                              uint32_t base_mip, uint32_t mip_count,
                              uint32_t base_slice, uint32_t slice_count,
                              uint32_t restricted_usage);
bool     gm_tex_swizzle_valid(uint8_t r, uint8_t g, uint8_t b, uint8_t a);
bool     gm_tex_linear_over_buffer_ok(uint32_t tex_type, uint32_t mtl_fmt,
                                      uint32_t mip_levels, uint32_t array_len,
                                      uint64_t bytes_per_row, uint64_t pitch_align,
                                      bool disable_env, bool imported_env, bool is_imported);

/* Pre-flight parameters for MTLIOAccelTexture IOSurface ioaccel_vram initialization.
 * Models Apple Metal's _mtlValidateStrideTextureParameters and MTLIOAccelTexture
 * invariants so unaligned or incompatible IOSurfaces fall back cleanly to host_import
 * standin instead of triggering MTLReportFailure (SIGABRT). */
typedef struct {
    uint32_t texture_type;
    uint32_t storage_mode;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mipmap_level_count;
    uint32_t array_length;
    uint32_t sample_count;
    uint32_t plane;
    uint32_t plane_count;
    uint32_t plane_width;
    uint32_t plane_height;
    uint32_t bytes_per_block;   /* Bytes per pixel (or per block_dim x block_dim block) */
    uint32_t block_dim;         /* 1 for uncompressed/packed, 4 for BC */
    bool     is_compressed;
    bool     is_depth_stencil;
    uint64_t bytes_per_row;
    uint64_t plane_offset;
    uint64_t alloc_size;
    uint64_t linear_align;      /* From [dev iosurface{ReadOnly,}TextureAlignmentBytes] */
    uint32_t max_dim_2d;        /* Device 2D texture dimension limit (16384 on RDNA4) */
} gm_ioaccel_tex_preflight_t;

/* Minimum bytesPerRow for regular, packed, compressed, and planar textures; 0 on invalid/overflow. */
uint64_t gm_tex_min_row_bytes(uint32_t width, uint32_t bytes_per_block, uint32_t block_dim);

/* Kernel GarnetSharedVramBo linear-import limits (match garnet_ioaccel_res_pure.h). */
#define GM_IOACCEL_MAX_BO_BYTES  (512ull << 20)
#define GM_IOACCEL_MAX_ROW_BYTES UINT64_C(0x10000000)

/* Returns true iff all MTLIOAccelTexture / _mtlValidateStrideTextureParameters and
 * Garnet ioaccel_vram requirements hold so super IOSurface init cannot abort. */
bool     gm_ioaccel_tex_preflight_ok(const gm_ioaccel_tex_preflight_t *p);

/* Shared-VRAM IOAccel import preflight: rejects iosurface_id == 0, invalid/unaligned-to-bpp
 * strides, and allocations (including 256B-aligned kernel vram_pitch) exceeding kernel BO
 * limits before IOAccelResourceCreate / IOACCEL_RES_IMPORT. */
bool     gm_ioaccel_tex_import_preflight_ok(uint32_t iosurface_id,
                                            const gm_ioaccel_tex_preflight_t *p);

/* Computed IOSurface backing properties for -[GarnetDevice copyIOSurfaceSharedTextureProperties:]. */
typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_element;
    uint32_t bytes_per_row;
    uint64_t alloc_size;
    uint32_t iosurface_pixel_format; /* FourCC or 0 if optional/unspecified */
} gm_shared_tex_iosurface_props_t;

/* Computes 256B-aligned bytesPerRow, 4 KiB-aligned allocSize, and IOSurface FourCC
 * for -[_MTLDevice newSharedTextureWithDescriptor:] -> copyIOSurfaceSharedTextureProperties:. */
bool     gm_shared_tex_iosurface_layout(uint32_t texture_type, uint32_t mtl_pixel_format,
                                        uint32_t width, uint32_t height, uint32_t depth,
                                        uint32_t mip_levels, uint32_t array_len, uint32_t sample_count,
                                        uint32_t bytes_per_pixel, bool is_compressed, bool is_depth_stencil,
                                        uint64_t linear_align, uint32_t max_dim_2d,
                                        gm_shared_tex_iosurface_props_t *out);

/* Returns validated linear texture pitch alignment (>= 256B and a multiple of format block bytes)
 * for -[GarnetDevice minLinearTexturePitchAlignmentForDescriptor:mustMatchExactly:]. */
uint32_t gm_min_linear_texture_pitch_alignment(uint32_t mtl_pixel_format,
                                               uint64_t linear_align,
                                               bool must_match_exactly);

/* Maps an IOSurface FourCC pixel format (or bytes_per_element when fourcc == 0) to
 * a Metal pixel format for newTextureWithSurface:buffer:; returns GM_PF_INVALID if unsupported. */
uint32_t gm_mtl_fmt_for_iosurface_fourcc(uint32_t fourcc, uint32_t bytes_per_element);

/* Max tile size (2 MiB) for pooling immutable deallocator-owned read-only NoCopy tiles
 * instead of per-tile kernel host-BO import / GEMVA / page-pin churn. */
#define GM_NOCOPY_TILE_POOL_MAX_BYTES (2ull << 20)

/* Returns true iff a NoCopy texture with an explicit deallocator transfers immutable
 * read-only tile bytes small enough to copy into a pooled Shared host-cached buffer
 * (preserving deallocator timing until buffer release while avoiding acd_kext_bo_import_host).
 * Returns false whenever deallocator is absent (caller may mutate ptr in-place), usage is
 * writable or Unknown, length exceeds max_bytes, or kill-switch is active. */
bool     gm_nocopy_tile_pool_eligible(bool has_deallocator, uint32_t usage,
                                      uint64_t length, uint64_t max_bytes,
                                      bool disable_env);

/* Returns true iff a _bufLinear texture needs a HOST_WRITE -> GPU preamble barrier for
 * the current command buffer. Writable _bufLinear textures require a per-CB host barrier
 * (essential on UMQ where no kernel submit preamble ACQUIRE_MEM runs); read-only aliases
 * only need the initial PREINITIALIZED -> GENERAL transition. */
bool     gm_buf_tex_linear_needs_host_barrier(bool is_buf_linear, bool host_read_only,
                                              bool linear_submitted, VkImageLayout layout);

/* Returns true iff a buffer-backed non-linear fallback OPTIMAL texture will be 100%
 * overwritten by gm_record_buffer_to_2d_image_ex on first use and can safely skip
 * synchronous rdna4_mem_zero_reused(). */
bool     gm_buf_tex_fallback_skip_zero_ok(uint32_t tex_type, uint32_t mip_levels,
                                          uint32_t array_len, uint32_t depth,
                                          uint32_t sample_count);

/* Plane geometry overflow & bounds validation. */
bool     gm_plane_validate(const gm_plane_geom_t *g, uint32_t bpp, uint64_t *req_bytes_out);
void     gm_plane_copy_rows(uint8_t *dst, const uint8_t *src, size_t width_bytes, size_t pitch, size_t rows);
/* Streaming-load (MOVNTDQA on x86_64 SSE4.1) row copy for emergency WC BAR0 VRAM readback. */
void     gm_plane_copy_rows_wc(uint8_t *dst, const uint8_t *src, size_t width_bytes, size_t pitch, size_t rows);

/* Format-list plan for shared-VRAM IOAccel VkImage creation/probing so mutable
 * sRGB/linear pairs (e.g. BGRA8/BGRA8_sRGB, RGBA8/RGBA8_sRGB) chain
 * VkImageFormatListCreateInfo and keep GFX12 DCC enabled in RADV. */
typedef struct {
    VkFormat formats[2];
    uint32_t format_count;
    bool     attach_format_list;
    bool     dcc_pair_compatible;
} gm_ioaccel_format_list_plan_t;

gm_ioaccel_format_list_plan_t gm_ioaccel_format_list_plan(VkFormat base_vk_fmt,
                                                          VkFormat srgb_partner,
                                                          VkImageCreateFlags image_flags,
                                                          VkImageUsageFlags image_usage);

/* Validates whether a Path-3 IOSurface staging buffer can be zero-copy imported via
 * VK_EXT_external_memory_host. macOS IOSurfaces are backed by whole 4 KiB VM pages
 * spanning [base, base + round_up(alloc_size, 4096)); fail closed if base is not page-
 * aligned, plane_offset is not 4-byte aligned, or the logical plane exceeds alloc_size. */
static inline bool gm_ios_staging_import_range_ok(uintptr_t base,
                                                  size_t plane_offset,
                                                  uint64_t stage_bytes,
                                                  size_t alloc_size) {
    if (base == 0u || (base & 4095u) != 0u) return false;
    if (stage_bytes == 0u || (plane_offset & 3u) != 0u) return false;
    if (alloc_size == 0u || alloc_size > (SIZE_MAX - 4095u)) return false;
    if ((uint64_t)plane_offset > (uint64_t)alloc_size) return false;
    if (stage_bytes > (uint64_t)alloc_size - (uint64_t)plane_offset) return false;
    const uint64_t vm_span = ((uint64_t)alloc_size + 4095ull) & ~4095ull;
    const uint64_t end = (uint64_t)plane_offset + stage_bytes;
    const uint64_t imp_end = (end + 4095ull) & ~4095ull;
    return imp_end <= vm_span;
}

/* Returns true when gm_capture_surface can skip CPU row copies: either the staging
 * buffer aliases the IOSurface zero-copy, or a recycled staging buffer already holds
 * the exact same non-zero IOSurfaceGetSeed snapshot. */
static inline bool gm_ios_capture_can_skip_cpu_copy(bool is_imported,
                                                    bool upload_valid,
                                                    uint32_t last_seed,
                                                    uint32_t cur_seed) {
    if (is_imported) return true;
    return upload_valid && cur_seed != 0u && cur_seed == last_seed;
}

/* Image layout transition barrier masks (supports VK_KHR_unified_image_layouts). */
gm_layout_barrier_t gm_tex_layout_barrier(VkImageLayout old_layout, VkImageLayout new_layout,
                                          bool unified_layouts);

/* Host Image Copy (HIC) eligibility & region bounds guard. */
bool     gm_hic_can_transfer(bool hic_supported, bool no_hic_env, bool is_optimal,
                             bool is_read, uint64_t transfer_bytes, uint64_t read_max_kb,
                             uint32_t ox, uint32_t oy, uint32_t oz,
                             uint32_t rw, uint32_t rh, uint32_t rd,
                             uint32_t mip_w, uint32_t mip_h, uint32_t mip_d);

/* Action for synchronizing a buffer-backed texture (root, view, or texel buffer)
 * when written by the GPU. Callers walk _parentTex to the root texture first. */
typedef enum {
    GM_BUF_TEX_WRITE_NONE = 0,
    GM_BUF_TEX_WRITE_DIRECT_BUF = 1, /* Linear alias or texel buffer: GPU writes parent buffer directly */
    GM_BUF_TEX_WRITE_STAGE_IMG = 2,  /* Optimal image fallback: defer image-to-buffer copy */
} gm_buf_tex_write_action_t;

gm_buf_tex_write_action_t gm_tex_parent_buf_write_action(bool has_parent_buf,
                                                         bool is_buf_linear,
                                                         bool is_texel,
                                                         bool host_read_only);
bool     gm_tex_parent_buf_should_touch_managed(bool has_parent_buf);

/* Fail-closed validation parameters for vkCmdCopyImage texture-to-texture blits. */
typedef struct {
    bool               src_has_image;
    bool               dst_has_image;
    bool               src_is_texel;
    bool               dst_is_texel;
    VkFormat           src_vk_fmt;
    VkFormat           dst_vk_fmt;
    VkImageAspectFlags src_valid_aspects;
    VkImageAspectFlags dst_valid_aspects;
    VkImageAspectFlags src_copy_aspect;
    VkImageAspectFlags dst_copy_aspect;
    uint8_t            src_bytes_per_block;
    uint8_t            dst_bytes_per_block;
    uint8_t            src_block_dim;
    uint8_t            dst_block_dim;
    uint32_t           src_samples;
    uint32_t           dst_samples;
    uint32_t           src_width;
    uint32_t           src_height;
    uint32_t           src_depth;
    uint32_t           src_mips;
    uint32_t           src_layers;
    uint32_t           src_parent_level;
    uint32_t           src_parent_slice;
    uint32_t           src_root_mips;
    uint32_t           src_root_layers;
    uint32_t           dst_width;
    uint32_t           dst_height;
    uint32_t           dst_depth;
    uint32_t           dst_mips;
    uint32_t           dst_layers;
    uint32_t           dst_parent_level;
    uint32_t           dst_parent_slice;
    uint32_t           dst_root_mips;
    uint32_t           dst_root_layers;
    uint64_t           src_slice;
    uint64_t           src_level;
    uint64_t           src_ox;
    uint64_t           src_oy;
    uint64_t           src_oz;
    uint64_t           dst_slice;
    uint64_t           dst_level;
    uint64_t           dst_ox;
    uint64_t           dst_oy;
    uint64_t           dst_oz;
    uint64_t           ext_w;
    uint64_t           ext_h;
    uint64_t           ext_d;
} gm_blit_copy_image_params_t;

typedef struct {
    uint32_t src_base_level;
    uint32_t dst_base_level;
    uint32_t level_count;
    uint32_t slice_count;
} gm_blit_whole_copy_plan_t;

bool     gm_blit_copy_image_compatible(const gm_blit_copy_image_params_t *p);
bool     gm_blit_subresource_range_ok(uint64_t src_slice, uint64_t src_level,
                                      uint64_t dst_slice, uint64_t dst_level,
                                      uint64_t slice_count, uint64_t level_count,
                                      uint32_t src_layers, uint32_t src_mips,
                                      uint32_t dst_layers, uint32_t dst_mips);
bool     gm_blit_whole_copy_plan(uint32_t src_w, uint32_t src_h, uint32_t src_d,
                                 uint32_t src_mips, uint32_t src_layers, uint8_t src_block_dim,
                                 uint32_t dst_w, uint32_t dst_h, uint32_t dst_d,
                                 uint32_t dst_mips, uint32_t dst_layers, uint8_t dst_block_dim,
                                 gm_blit_whole_copy_plan_t *out);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_TEXTURE_FORMAT_H */
